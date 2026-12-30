/* Copyright (c) 2021 OceanBase and/or its affiliates. All rights reserved.
miniob is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
         http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

//
// Created by Wangyunlai on 2022/07/05.
//

#include "sql/expr/expression.h"
#include "sql/expr/tuple.h"
#include "sql/expr/arithmetic_operator.hpp"
#include "sql/parser/parse_defs.h"
#include "sql/stmt/select_stmt.h"
#include "sql/optimizer/logical_plan_generator.h"
#include "sql/optimizer/physical_plan_generator.h"
#include "sql/operator/logical_operator.h"
#include "sql/operator/physical_operator.h"
#include "session/session.h"
#include "storage/trx/trx.h"

using namespace std;

RC FieldExpr::get_value(const Tuple &tuple, Value &value) const
{
  const Tuple *row = outer_ ? outer_->tuple : &tuple;
  if (row == nullptr) {
    return RC::INTERNAL;
  }
  return row->find_cell(TupleCellSpec(table_name(), field_name()), value);
}

bool FieldExpr::equal(const Expression &other) const
{
  if (this == &other) {
    return true;
  }
  if (other.type() != ExprType::FIELD) {
    return false;
  }
  const auto &other_field_expr = static_cast<const FieldExpr &>(other);
  return outer_ == other_field_expr.outer_ && table_name() == other_field_expr.table_name() && field_name() == other_field_expr.field_name();
}

// TODO: 在进行表达式计算时，`chunk` 包含了所有列，因此可以通过 `field_id` 获取到对应列。
// 后续可以优化成在 `FieldExpr` 中存储 `chunk` 中某列的位置信息。
RC FieldExpr::get_column(Chunk &chunk, Column &column)
{
  if (pos_ != -1) {
    column.reference(chunk.column(pos_));
  } else {
    column.reference(chunk.column(field().meta()->field_id()));
  }
  return RC::SUCCESS;
}

bool ValueExpr::equal(const Expression &other) const
{
  if (this == &other) {
    return true;
  }
  if (other.type() != ExprType::VALUE) {
    return false;
  }
  const auto &other_value_expr = static_cast<const ValueExpr &>(other);
  return value_.compare(other_value_expr.get_value()) == 0;
}

RC ValueExpr::get_value(const Tuple &tuple, Value &value) const
{
  value = value_;
  return RC::SUCCESS;
}

RC ValueExpr::get_column(Chunk &chunk, Column &column)
{
  column.init(value_, chunk.rows());
  return RC::SUCCESS;
}

/////////////////////////////////////////////////////////////////////////////////
CastExpr::CastExpr(unique_ptr<Expression> child, AttrType cast_type) : child_(std::move(child)), cast_type_(cast_type)
{}

CastExpr::~CastExpr() {}

RC CastExpr::cast(const Value &value, Value &cast_value) const
{
  RC rc = RC::SUCCESS;
  if (value.is_null()) {
    cast_value = value;
    cast_value.set_type(cast_type_);
    return rc;
  }
  if (this->value_type() == value.attr_type()) {
    cast_value = value;
    return rc;
  }
  rc = Value::cast_to(value, cast_type_, cast_value);
  return rc;
}

namespace {
thread_local Session *g_subquery_session = nullptr;
thread_local Trx     *g_subquery_trx     = nullptr;
}

struct SubqueryExpr::State
{
  unique_ptr<SelectSqlNode> query;
  unique_ptr<SelectStmt>    stmt;
  AttrType                  value_type = AttrType::UNDEFINED;

  shared_ptr<OuterRow>         outer;
  bool                         evaluated = false;
  bool                         allow_multiple_rows = false;
  RC                           result_rc = RC::SUCCESS;
  vector<Value>                values;
  unique_ptr<PhysicalOperator> physical_operator;
};

namespace {
thread_local vector<std::weak_ptr<SubqueryExpr::State>> g_pending_subqueries;
}

SubqueryExpr::SubqueryExpr(unique_ptr<SelectSqlNode> subquery) : state_(make_shared<State>())
{
  state_->query = std::move(subquery);
  g_pending_subqueries.emplace_back(state_);
}

SubqueryExpr::~SubqueryExpr() = default;

unique_ptr<Expression> SubqueryExpr::copy() const
{
  auto copied = make_unique<SubqueryExpr>(nullptr);
  copied->state_ = state_;
  return copied;
}

bool SubqueryExpr::equal(const Expression &other) const
{
  if (this == &other) {
    return true;
  }
  if (other.type() != ExprType::SUBQUERY) {
    return false;
  }
  const auto &other_subquery = static_cast<const SubqueryExpr &>(other);
  return state_ == other_subquery.state_;
}

AttrType SubqueryExpr::value_type() const { return state_->value_type; }

SelectSqlNode *SubqueryExpr::subquery() { return state_->query.get(); }

const SelectStmt *SubqueryExpr::bound_statement() const { return state_->stmt.get(); }

void SubqueryExpr::set_bound_statement(unique_ptr<SelectStmt> stmt, AttrType type)
{
  state_->stmt       = std::move(stmt);
  state_->value_type = type;
  state_->evaluated  = false;
  state_->result_rc  = RC::SUCCESS;
  state_->values.clear();
  state_->physical_operator.reset();
}

void SubqueryExpr::set_execution_context(Session *session, Trx *trx)
{
  g_subquery_session = session;
  g_subquery_trx     = trx;
}

void SubqueryExpr::clear_execution_context()
{
  g_subquery_session = nullptr;
  g_subquery_trx     = nullptr;
}

void SubqueryExpr::set_allow_multiple_rows(bool allow)
{
  state_->allow_multiple_rows = allow;
}

RC SubqueryExpr::evaluate_state(State &state, vector<Value> &values)
{
  if (state.evaluated) {
    values = state.values;
    return state.result_rc;
  }

  RC rc = RC::SUCCESS;
  if (!state.stmt) {
    rc = RC::INVALID_ARGUMENT;
  } else if (g_subquery_session == nullptr || g_subquery_trx == nullptr) {
    LOG_WARN("subquery execution context is not available");
    rc = RC::INTERNAL;
  }

  if (rc == RC::SUCCESS && !state.physical_operator) {
    LogicalPlanGenerator logical_generator;
    unique_ptr<LogicalOperator> logical_operator;
    rc = logical_generator.create(state.stmt.get(), logical_operator);
    if (OB_FAIL(rc)) {
      LOG_WARN("failed to create subquery logical plan. rc=%s", strrc(rc));
    } else {
      PhysicalPlanGenerator physical_generator;
      rc = physical_generator.create(*logical_operator, state.physical_operator, g_subquery_session);
      if (OB_FAIL(rc)) {
        LOG_WARN("failed to create subquery physical plan. rc=%s", strrc(rc));
      }
    }
  }

  vector<Value> result;
  if (rc == RC::SUCCESS) {
    PhysicalOperator *oper = state.physical_operator.get();
    rc = oper->open(g_subquery_trx);
    if (rc == RC::SUCCESS) {
      while (OB_SUCC(rc = oper->next())) {
        Tuple *tuple = oper->current_tuple();
        if (tuple == nullptr) {
          rc = RC::INTERNAL;
          break;
        }
        Value value;
        rc = tuple->cell_at(0, value);
        if (OB_FAIL(rc)) {
          break;
        }
        result.emplace_back(std::move(value));
      }
      if (rc == RC::RECORD_EOF) {
        rc = RC::SUCCESS;
      }
      RC close_rc = oper->close();
      if (rc == RC::SUCCESS) {
        rc = close_rc;
      }
    }
  }

  // 相关子查询的结果随外层记录变化，不能缓存。
  if (state.outer) {
    values = std::move(result);
    return rc;
  }
  state.evaluated = true;
  state.result_rc = rc;
  state.values    = result;
  values            = std::move(result);
  return rc;
}

shared_ptr<OuterRow> SubqueryExpr::bind_outer_row()
{
  if (!state_->outer) {
    state_->outer = make_shared<OuterRow>();
  }
  return state_->outer;
}

RC SubqueryExpr::execute(const Tuple &tuple, vector<Value> &values) const
{
  if (!state_->outer) {
    return evaluate_state(*state_, values);
  }

  // 沿用执行计划，换一行重新计算，结束后清空指针。
  state_->outer->tuple = &tuple;
  RC rc = evaluate_state(*state_, values);
  state_->outer->tuple = nullptr;
  return rc;
}

RC SubqueryExpr::prepare_all_scalar()
{
  vector<std::weak_ptr<State>> pending;
  pending.swap(g_pending_subqueries);

  RC rc = RC::SUCCESS;
  for (std::weak_ptr<State> &weak_state : pending) {
    shared_ptr<State> state = weak_state.lock();
    if (!state || state->outer || state->evaluated || !state->stmt) {
      continue;
    }
    vector<Value> values;
    rc = evaluate_state(*state, values);
    if (OB_FAIL(rc)) {
      break;
    }
    if (!state->allow_multiple_rows && values.size() > 1) {
      LOG_WARN("scalar subquery returned more than one row");
      state->result_rc = RC::INVALID_ARGUMENT;
      state->values.clear();  // get_value 将返回相同的错误。
      rc = RC::INVALID_ARGUMENT;
      break;
    }
  }
  return rc;
}

RC SubqueryExpr::get_value(const Tuple &tuple, Value &value) const
{
  vector<Value> values;
  RC rc = execute(tuple, values);
  if (OB_FAIL(rc)) {
    return rc;
  }
  if (values.size() > 1) {
    LOG_WARN("scalar subquery returned more than one row");
    return RC::INVALID_ARGUMENT;
  }
  if (values.empty()) {
    value.reset();
    value.set_type(state_->value_type);
    value.set_null(true);
    return RC::SUCCESS;
  }
  value = values.front();
  return RC::SUCCESS;
}

bool InExpr::equal(const Expression &other) const
{
  if (this == &other) {
    return true;
  }
  if (other.type() != ExprType::IN) {
    return false;
  }
  const auto &other_in = static_cast<const InExpr &>(other);
  return negated_ == other_in.negated_ && left_->equal(*other_in.left_) && right_->equal(*other_in.right_);
}

RC InExpr::get_value(const Tuple &tuple, Value &value) const
{
  Value left_value;
  RC rc = left_->get_value(tuple, left_value);
  if (OB_FAIL(rc)) {
    return rc;
  }

  auto *subquery = dynamic_cast<SubqueryExpr *>(right_.get());
  if (subquery == nullptr) {
    LOG_WARN("IN right operand is not a subquery");
    return RC::INTERNAL;
  }

  vector<Value> values;
  rc = subquery->execute(tuple, values);
  if (OB_FAIL(rc)) {
    return rc;
  }

  if (values.empty()) {
    value.set_boolean(negated_);
    return RC::SUCCESS;
  }
  if (left_value.is_null()) {
    value.reset();
    value.set_type(AttrType::BOOLEANS);
    value.set_null(true);
    return RC::SUCCESS;
  }

  bool found    = false;
  bool has_null = false;
  for (const Value &candidate : values) {
    if (candidate.is_null()) {
      has_null = true;
    } else if (left_value.compare(candidate) == 0) {
      found = true;
      break;
    }
  }

  if (found) {
    value.set_boolean(!negated_);
  } else if (has_null) {
    value.reset();
    value.set_type(AttrType::BOOLEANS);
    value.set_null(true);
  } else {
    value.set_boolean(negated_);
  }
  return RC::SUCCESS;
}

RC CastExpr::get_value(const Tuple &tuple, Value &result) const
{
  Value value;
  RC rc = child_->get_value(tuple, value);
  if (rc != RC::SUCCESS) {
    return rc;
  }

  return cast(value, result);
}

RC CastExpr::get_column(Chunk &chunk, Column &column)
{
  Column child_column;
  RC rc = child_->get_column(chunk, child_column);
  if (rc != RC::SUCCESS) {
    return rc;
  }
  column.init(cast_type_, child_column.attr_len());
  for (int i = 0; i < child_column.count(); ++i) {
    Value value = child_column.get_value(i);
    Value cast_value;
    rc = cast(value, cast_value);
    if (rc != RC::SUCCESS) {
      return rc;
    }
    column.append_value(cast_value);
  }
  return rc;
}

RC CastExpr::try_get_value(Value &result) const
{
  Value value;
  RC rc = child_->try_get_value(value);
  if (rc != RC::SUCCESS) {
    return rc;
  }

  return cast(value, result);
}

////////////////////////////////////////////////////////////////////////////////

ComparisonExpr::ComparisonExpr(CompOp comp, unique_ptr<Expression> left, unique_ptr<Expression> right)
    : comp_(comp), left_(std::move(left)), right_(std::move(right))
{
}

ComparisonExpr::~ComparisonExpr() {}

RC ComparisonExpr::compare_value(const Value &left, const Value &right, Value &result) const
{
  RC  rc         = RC::SUCCESS;
  if (comp_ == IS_NULL || comp_ == IS_NOT_NULL) {
    bool is_null = left.is_null();
    result.set_boolean(comp_ == IS_NULL ? is_null : !is_null);
    return rc;
  }
  if (left.is_null() || right.is_null()) {
    result.reset();
    result.set_type(AttrType::BOOLEANS);
    result.set_null(true);
    return rc;
  }

  int cmp_result = left.compare(right);
  bool bool_result = false;
  switch (comp_) {
    case EQUAL_TO: {
      bool_result = (0 == cmp_result);
    } break;
    case LESS_EQUAL: {
      bool_result = (cmp_result <= 0);
    } break;
    case NOT_EQUAL: {
      bool_result = (cmp_result != 0);
    } break;
    case LESS_THAN: {
      bool_result = (cmp_result < 0);
    } break;
    case GREAT_EQUAL: {
      bool_result = (cmp_result >= 0);
    } break;
    case GREAT_THAN: {
      bool_result = (cmp_result > 0);
    } break;
    default: {
      LOG_WARN("unsupported comparison. %d", comp_);
      rc = RC::INTERNAL;
    } break;
  }

  if (rc == RC::SUCCESS) {
    result.set_boolean(bool_result);
  }
  return rc;
}

RC ComparisonExpr::try_get_value(Value &cell) const
{
  if (left_->type() == ExprType::VALUE && right_->type() == ExprType::VALUE) {
    ValueExpr *  left_value_expr  = static_cast<ValueExpr *>(left_.get());
    ValueExpr *  right_value_expr = static_cast<ValueExpr *>(right_.get());
    const Value &left_cell        = left_value_expr->get_value();
    const Value &right_cell       = right_value_expr->get_value();

    RC rc = compare_value(left_cell, right_cell, cell);
    if (rc != RC::SUCCESS) {
      LOG_WARN("failed to compare tuple cells. rc=%s", strrc(rc));
    }
    return rc;
  }

  return RC::INVALID_ARGUMENT;
}

RC ComparisonExpr::get_value(const Tuple &tuple, Value &value) const
{
  Value left_value;
  Value right_value;

  RC rc = left_->get_value(tuple, left_value);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get value of left expression. rc=%s", strrc(rc));
    return rc;
  }
  if (comp_ != IS_NULL && comp_ != IS_NOT_NULL) {
    rc = right_->get_value(tuple, right_value);
    if (rc != RC::SUCCESS) {
      LOG_WARN("failed to get value of right expression. rc=%s", strrc(rc));
      return rc;
    }
  }

  return compare_value(left_value, right_value, value);
}

RC ComparisonExpr::eval(Chunk &chunk, vector<uint8_t> &select)
{
  RC     rc = RC::SUCCESS;
  Column left_column;
  Column right_column;

  rc = left_->get_column(chunk, left_column);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get value of left expression. rc=%s", strrc(rc));
    return rc;
  }
  rc = right_->get_column(chunk, right_column);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get value of right expression. rc=%s", strrc(rc));
    return rc;
  }
  if (left_column.attr_type() != right_column.attr_type()) {
    LOG_WARN("cannot compare columns with different types");
    return RC::INTERNAL;
  }
  if (left_column.attr_type() == AttrType::INTS) {
    rc = compare_column<int>(left_column, right_column, select);
  } else if (left_column.attr_type() == AttrType::FLOATS) {
    rc = compare_column<float>(left_column, right_column, select);
  } else if (left_column.attr_type() == AttrType::CHARS) {
    int rows = 0;
    if (left_column.column_type() == Column::Type::CONSTANT_COLUMN) {
      rows = right_column.count();
    } else {
      rows = left_column.count();
    }
    for (int i = 0; i < rows; ++i) {
      Value left_val = left_column.get_value(i);
      Value right_val = right_column.get_value(i);
      Value       result;
      rc                   = compare_value(left_val, right_val, result);
      if (rc != RC::SUCCESS) {
        LOG_WARN("failed to compare tuple cells. rc=%s", strrc(rc));
        return rc;
      }
      select[i] &= (!result.is_null() && result.get_boolean()) ? 1 : 0;
    }

  } else {
    LOG_WARN("unsupported data type %d", left_column.attr_type());
    return RC::INTERNAL;
  }
  return rc;
}

template <typename T>
RC ComparisonExpr::compare_column(const Column &left, const Column &right, vector<uint8_t> &result) const
{
  RC rc = RC::SUCCESS;

  bool left_const  = left.column_type() == Column::Type::CONSTANT_COLUMN;
  bool right_const = right.column_type() == Column::Type::CONSTANT_COLUMN;
  if (left_const && right_const) {
    compare_result<T, true, true>((T *)left.data(), (T *)right.data(), left.count(), result, comp_);
  } else if (left_const && !right_const) {
    compare_result<T, true, false>((T *)left.data(), (T *)right.data(), right.count(), result, comp_);
  } else if (!left_const && right_const) {
    compare_result<T, false, true>((T *)left.data(), (T *)right.data(), left.count(), result, comp_);
  } else {
    compare_result<T, false, false>((T *)left.data(), (T *)right.data(), left.count(), result, comp_);
  }
  return rc;
}

////////////////////////////////////////////////////////////////////////////////
ConjunctionExpr::ConjunctionExpr(Type type, vector<unique_ptr<Expression>> &children)
    : conjunction_type_(type), children_(std::move(children))
{}

RC ConjunctionExpr::get_value(const Tuple &tuple, Value &value) const
{
  RC rc = RC::SUCCESS;
  if (children_.empty()) {
    value.set_boolean(true);
    return rc;
  }

  Value tmp_value;
  bool  has_null = false;
  for (const unique_ptr<Expression> &expr : children_) {
    rc = expr->get_value(tuple, tmp_value);
    if (rc != RC::SUCCESS) {
      LOG_WARN("failed to get value by child expression. rc=%s", strrc(rc));
      return rc;
    }
    if (tmp_value.is_null()) {
      has_null = true;
      continue;
    }
    bool bool_value = tmp_value.get_boolean();
    if ((conjunction_type_ == Type::AND && !bool_value) || (conjunction_type_ == Type::OR && bool_value)) {
      value.set_boolean(bool_value);
      return rc;
    }
  }

  if (has_null) {
    value.reset();
    value.set_type(AttrType::BOOLEANS);
    value.set_null(true);
    return rc;
  }

  bool default_value = (conjunction_type_ == Type::AND);
  value.set_boolean(default_value);
  return rc;
}

////////////////////////////////////////////////////////////////////////////////

ArithmeticExpr::ArithmeticExpr(ArithmeticExpr::Type type, Expression *left, Expression *right)
    : arithmetic_type_(type), left_(left), right_(right)
{}
ArithmeticExpr::ArithmeticExpr(ArithmeticExpr::Type type, unique_ptr<Expression> left, unique_ptr<Expression> right)
    : arithmetic_type_(type), left_(std::move(left)), right_(std::move(right))
{}

bool ArithmeticExpr::equal(const Expression &other) const
{
  if (this == &other) {
    return true;
  }
  if (type() != other.type()) {
    return false;
  }
  auto &other_arith_expr = static_cast<const ArithmeticExpr &>(other);
  if (arithmetic_type_ != other_arith_expr.arithmetic_type() || !left_->equal(*other_arith_expr.left_)) {
    return false;
  }
  if (!right_ && !other_arith_expr.right_) {
    return true;
  }
  if (!right_ || !other_arith_expr.right_) {
    return false;
  }
  return right_->equal(*other_arith_expr.right_);
}
AttrType ArithmeticExpr::value_type() const
{
  if (!right_) {
    return left_->value_type();
  }

  if ((left_->value_type() == AttrType::INTS) &&
   (right_->value_type() == AttrType::INTS) &&
      arithmetic_type_ != Type::DIV) {
    return AttrType::INTS;
  }

  return AttrType::FLOATS;
}

RC ArithmeticExpr::calc_value(const Value &left_value, const Value &right_value, Value &value) const
{
  RC rc = RC::SUCCESS;

  const AttrType target_type = value_type();
  value.set_type(target_type);
  if (left_value.is_null() || (right_ && right_value.is_null())) {
    value.reset();
    value.set_type(target_type);
    value.set_null(true);
    return rc;
  }

  switch (arithmetic_type_) {
    case Type::ADD: {
      Value::add(left_value, right_value, value);
    } break;

    case Type::SUB: {
      Value::subtract(left_value, right_value, value);
    } break;

    case Type::MUL: {
      Value::multiply(left_value, right_value, value);
    } break;

    case Type::DIV: {
      Value::divide(left_value, right_value, value);
    } break;

    case Type::NEGATIVE: {
      Value::negative(left_value, value);
    } break;

    default: {
      rc = RC::INTERNAL;
      LOG_WARN("unsupported arithmetic type. %d", arithmetic_type_);
    } break;
  }
  return rc;
}

template <bool LEFT_CONSTANT, bool RIGHT_CONSTANT>
RC ArithmeticExpr::execute_calc(
    const Column &left, const Column &right, Column &result, Type type, AttrType attr_type) const
{
  RC rc = RC::SUCCESS;
  switch (type) {
    case Type::ADD: {
      if (attr_type == AttrType::INTS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, int, AddOperator>(
            (int *)left.data(), (int *)right.data(), (int *)result.data(), result.capacity());
      } else if (attr_type == AttrType::FLOATS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, float, AddOperator>(
            (float *)left.data(), (float *)right.data(), (float *)result.data(), result.capacity());
      } else {
        rc = RC::UNIMPLEMENTED;
      }
    } break;
    case Type::SUB:
      if (attr_type == AttrType::INTS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, int, SubtractOperator>(
            (int *)left.data(), (int *)right.data(), (int *)result.data(), result.capacity());
      } else if (attr_type == AttrType::FLOATS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, float, SubtractOperator>(
            (float *)left.data(), (float *)right.data(), (float *)result.data(), result.capacity());
      } else {
        rc = RC::UNIMPLEMENTED;
      }
      break;
    case Type::MUL:
      if (attr_type == AttrType::INTS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, int, MultiplyOperator>(
            (int *)left.data(), (int *)right.data(), (int *)result.data(), result.capacity());
      } else if (attr_type == AttrType::FLOATS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, float, MultiplyOperator>(
            (float *)left.data(), (float *)right.data(), (float *)result.data(), result.capacity());
      } else {
        rc = RC::UNIMPLEMENTED;
      }
      break;
    case Type::DIV:
      if (attr_type == AttrType::INTS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, int, DivideOperator>(
            (int *)left.data(), (int *)right.data(), (int *)result.data(), result.capacity());
      } else if (attr_type == AttrType::FLOATS) {
        binary_operator<LEFT_CONSTANT, RIGHT_CONSTANT, float, DivideOperator>(
            (float *)left.data(), (float *)right.data(), (float *)result.data(), result.capacity());
      } else {
        rc = RC::UNIMPLEMENTED;
      }
      break;
    case Type::NEGATIVE:
      if (attr_type == AttrType::INTS) {
        unary_operator<LEFT_CONSTANT, int, NegateOperator>((int *)left.data(), (int *)result.data(), result.capacity());
      } else if (attr_type == AttrType::FLOATS) {
        unary_operator<LEFT_CONSTANT, float, NegateOperator>(
            (float *)left.data(), (float *)result.data(), result.capacity());
      } else {
        rc = RC::UNIMPLEMENTED;
      }
      break;
    default: rc = RC::UNIMPLEMENTED; break;
  }
  if (rc == RC::SUCCESS) {
    result.set_count(result.capacity());
  }
  return rc;
}

RC ArithmeticExpr::get_value(const Tuple &tuple, Value &value) const
{
  RC rc = RC::SUCCESS;

  Value left_value;
  Value right_value;

  rc = left_->get_value(tuple, left_value);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get value of left expression. rc=%s", strrc(rc));
    return rc;
  }
  if (right_) {
    rc = right_->get_value(tuple, right_value);
    if (rc != RC::SUCCESS) {
      LOG_WARN("failed to get value of right expression. rc=%s", strrc(rc));
      return rc;
    }
  }
  return calc_value(left_value, right_value, value);
}

RC ArithmeticExpr::get_column(Chunk &chunk, Column &column)
{
  RC rc = RC::SUCCESS;
  if (pos_ != -1) {
    column.reference(chunk.column(pos_));
    return rc;
  }
  Column left_column;
  Column right_column;

  rc = left_->get_column(chunk, left_column);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get column of left expression. rc=%s", strrc(rc));
    return rc;
  }
  rc = right_->get_column(chunk, right_column);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get column of right expression. rc=%s", strrc(rc));
    return rc;
  }
  return calc_column(left_column, right_column, column);
}

RC ArithmeticExpr::calc_column(const Column &left_column, const Column &right_column, Column &column) const
{
  RC rc = RC::SUCCESS;

  const AttrType target_type = value_type();
  column.init(target_type, left_column.attr_len(), max(left_column.count(), right_column.count()));
  bool left_const  = left_column.column_type() == Column::Type::CONSTANT_COLUMN;
  bool right_const = right_column.column_type() == Column::Type::CONSTANT_COLUMN;
  if (left_const && right_const) {
    column.set_column_type(Column::Type::CONSTANT_COLUMN);
    rc = execute_calc<true, true>(left_column, right_column, column, arithmetic_type_, target_type);
  } else if (left_const && !right_const) {
    column.set_column_type(Column::Type::NORMAL_COLUMN);
    rc = execute_calc<true, false>(left_column, right_column, column, arithmetic_type_, target_type);
  } else if (!left_const && right_const) {
    column.set_column_type(Column::Type::NORMAL_COLUMN);
    rc = execute_calc<false, true>(left_column, right_column, column, arithmetic_type_, target_type);
  } else {
    column.set_column_type(Column::Type::NORMAL_COLUMN);
    rc = execute_calc<false, false>(left_column, right_column, column, arithmetic_type_, target_type);
  }
  return rc;
}

RC ArithmeticExpr::try_get_value(Value &value) const
{
  RC rc = RC::SUCCESS;

  Value left_value;
  Value right_value;

  rc = left_->try_get_value(left_value);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to get value of left expression. rc=%s", strrc(rc));
    return rc;
  }

  if (right_) {
    rc = right_->try_get_value(right_value);
    if (rc != RC::SUCCESS) {
      LOG_WARN("failed to get value of right expression. rc=%s", strrc(rc));
      return rc;
    }
  }

  return calc_value(left_value, right_value, value);
}

////////////////////////////////////////////////////////////////////////////////

UnboundAggregateExpr::UnboundAggregateExpr(const char *aggregate_name, Expression *child)
    : aggregate_name_(aggregate_name), child_(child)
{}

UnboundAggregateExpr::UnboundAggregateExpr(const char *aggregate_name, unique_ptr<Expression> child)
    : aggregate_name_(aggregate_name), child_(std::move(child))
{}

////////////////////////////////////////////////////////////////////////////////
AggregateExpr::AggregateExpr(Type type, Expression *child) : aggregate_type_(type), child_(child) {}

AggregateExpr::AggregateExpr(Type type, unique_ptr<Expression> child) : aggregate_type_(type), child_(std::move(child))
{}

RC AggregateExpr::get_column(Chunk &chunk, Column &column)
{
  RC rc = RC::SUCCESS;
  if (pos_ != -1) {
    column.reference(chunk.column(pos_));
  } else {
    rc = RC::INTERNAL;
  }
  return rc;
}

bool AggregateExpr::equal(const Expression &other) const
{
  if (this == &other) {
    return true;
  }
  if (other.type() != type()) {
    return false;
  }
  const AggregateExpr &other_aggr_expr = static_cast<const AggregateExpr &>(other);
  return aggregate_type_ == other_aggr_expr.aggregate_type() && child_->equal(*other_aggr_expr.child());
}

unique_ptr<Aggregator> AggregateExpr::create_aggregator() const
{
  unique_ptr<Aggregator> aggregator;
  switch (aggregate_type_) {
    case Type::COUNT: return make_unique<CountAggregator>();
    case Type::AVG: return make_unique<AvgAggregator>();
    case Type::MAX: return make_unique<ExtremumAggregator>(true);
    case Type::MIN: return make_unique<ExtremumAggregator>(false);
    case Type::SUM: {
      aggregator = make_unique<SumAggregator>();
      break;
    }
    default: {
      ASSERT(false, "unsupported aggregate type");
      break;
    }
  }
  return aggregator;
}

RC AggregateExpr::get_value(const Tuple &tuple, Value &value) const
{
  return tuple.find_cell(TupleCellSpec(name()), value);
}

RC AggregateExpr::type_from_string(const char *type_str, AggregateExpr::Type &type)
{
  RC rc = RC::SUCCESS;
  if (0 == strcasecmp(type_str, "count")) {
    type = Type::COUNT;
  } else if (0 == strcasecmp(type_str, "sum")) {
    type = Type::SUM;
  } else if (0 == strcasecmp(type_str, "avg")) {
    type = Type::AVG;
  } else if (0 == strcasecmp(type_str, "max")) {
    type = Type::MAX;
  } else if (0 == strcasecmp(type_str, "min")) {
    type = Type::MIN;
  } else {
    rc = RC::INVALID_ARGUMENT;
  }
  return rc;
}

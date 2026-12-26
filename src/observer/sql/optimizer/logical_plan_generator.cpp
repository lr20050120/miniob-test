/* Copyright (c) 2023 OceanBase and/or its affiliates. All rights reserved.
miniob is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
         http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

//
// Created by Wangyunlai on 2023/08/16.
//

#include "sql/optimizer/logical_plan_generator.h"

#include "common/log/log.h"
#include <set>
#include <cstring>

#include "sql/operator/calc_logical_operator.h"
#include "sql/operator/delete_logical_operator.h"
#include "sql/operator/explain_logical_operator.h"
#include "sql/operator/insert_logical_operator.h"
#include "sql/operator/join_logical_operator.h"
#include "sql/operator/logical_operator.h"
#include "sql/operator/predicate_logical_operator.h"
#include "sql/operator/project_logical_operator.h"
#include "sql/operator/table_get_logical_operator.h"
#include "sql/operator/group_by_logical_operator.h"
#include "sql/operator/sort_logical_operator.h"

#include "sql/stmt/calc_stmt.h"
#include "sql/stmt/delete_stmt.h"
#include "sql/stmt/update_stmt.h"
#include "sql/operator/update_logical_operator.h"
#include "sql/stmt/explain_stmt.h"
#include "sql/stmt/filter_stmt.h"
#include "sql/stmt/insert_stmt.h"
#include "sql/stmt/select_stmt.h"
#include "sql/stmt/stmt.h"

#include "sql/expr/expression_iterator.h"

using namespace std;
using namespace common;

RC LogicalPlanGenerator::create(Stmt *stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  RC rc = RC::SUCCESS;
  switch (stmt->type()) {
    case StmtType::CALC: {
      CalcStmt *calc_stmt = static_cast<CalcStmt *>(stmt);

      rc = create_plan(calc_stmt, logical_operator);
    } break;

    case StmtType::SELECT: {
      SelectStmt *select_stmt = static_cast<SelectStmt *>(stmt);

      rc = create_plan(select_stmt, logical_operator);
    } break;

    case StmtType::INSERT: {
      InsertStmt *insert_stmt = static_cast<InsertStmt *>(stmt);

      rc = create_plan(insert_stmt, logical_operator);
    } break;

    case StmtType::DELETE: {
      DeleteStmt *delete_stmt = static_cast<DeleteStmt *>(stmt);

      logical_operator = make_unique<DeleteLogicalOperator>(delete_stmt->table());
      rc = add_write_scan(delete_stmt->table(), delete_stmt->filter_stmt(), *logical_operator);
    } break;

    case StmtType::UPDATE: {
      auto *update = static_cast<UpdateStmt *>(stmt);
      logical_operator = make_unique<UpdateLogicalOperator>(update->table(), update->field(), update->value());
      rc = add_write_scan(update->table(), update->filter_stmt(), *logical_operator);
    } break;

    case StmtType::EXPLAIN: {
      ExplainStmt *explain_stmt = static_cast<ExplainStmt *>(stmt);

      rc = create_plan(explain_stmt, logical_operator);
    } break;
    default: {
      rc = RC::UNIMPLEMENTED;
    }
  }
  return rc;
}

RC LogicalPlanGenerator::create_plan(CalcStmt *calc_stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  logical_operator.reset(new CalcLogicalOperator(std::move(calc_stmt->expressions())));
  return RC::SUCCESS;
}

namespace {

void split_conjunction(unique_ptr<Expression> expr, vector<unique_ptr<Expression>> &leaves)
{
  if (!expr) {
    return;
  }
  if (expr->type() == ExprType::CONJUNCTION) {
    auto &conjunction = static_cast<ConjunctionExpr &>(*expr);
    if (conjunction.conjunction_type() == ConjunctionExpr::Type::AND) {
      for (unique_ptr<Expression> &child : conjunction.children()) {
        split_conjunction(std::move(child), leaves);
      }
      return;
    }
  }
  leaves.emplace_back(std::move(expr));
}

void collect_referenced_tables(Expression *expr, const vector<Table *> &tables, set<int> &referenced, bool &has_subquery)
{
  if (expr == nullptr) {
    return;
  }
  switch (expr->type()) {
    case ExprType::FIELD: {
      auto *field = static_cast<FieldExpr *>(expr);
      for (size_t i = 0; i < tables.size(); ++i) {
        if (strcmp(field->table_name(), tables[i]->name()) == 0) {
          referenced.insert(static_cast<int>(i));
          break;
        }
      }
    } break;

    case ExprType::SUBQUERY: {
      has_subquery = true;
    } break;

    case ExprType::CAST: {
      collect_referenced_tables(static_cast<CastExpr *>(expr)->child().get(), tables, referenced, has_subquery);
    } break;

    case ExprType::COMPARISON: {
      auto *comparison = static_cast<ComparisonExpr *>(expr);
      collect_referenced_tables(comparison->left().get(), tables, referenced, has_subquery);
      collect_referenced_tables(comparison->right().get(), tables, referenced, has_subquery);
    } break;

    case ExprType::CONJUNCTION: {
      auto &conjunction = static_cast<ConjunctionExpr &>(*expr);
      for (unique_ptr<Expression> &child : conjunction.children()) {
        collect_referenced_tables(child.get(), tables, referenced, has_subquery);
      }
    } break;

    case ExprType::ARITHMETIC: {
      auto *arithmetic = static_cast<ArithmeticExpr *>(expr);
      collect_referenced_tables(arithmetic->left().get(), tables, referenced, has_subquery);
      collect_referenced_tables(arithmetic->right().get(), tables, referenced, has_subquery);
    } break;

    case ExprType::AGGREGATION: {
      collect_referenced_tables(static_cast<AggregateExpr *>(expr)->child().get(), tables, referenced, has_subquery);
    } break;

    case ExprType::IN: {
      auto *in_expr = static_cast<InExpr *>(expr);
      collect_referenced_tables(in_expr->left().get(), tables, referenced, has_subquery);
      collect_referenced_tables(in_expr->right().get(), tables, referenced, has_subquery);
    } break;

    default:
      break;
  }
}

unique_ptr<Expression> combine_conjunction(vector<unique_ptr<Expression>> &predicates)
{
  if (predicates.empty()) {
    return nullptr;
  }
  if (predicates.size() == 1) {
    return std::move(predicates.front());
  }
  return make_unique<ConjunctionExpr>(ConjunctionExpr::Type::AND, predicates);
}

unique_ptr<LogicalOperator> wrap_predicate(
    unique_ptr<LogicalOperator> child, vector<unique_ptr<Expression>> &predicates)
{
  unique_ptr<Expression> predicate = combine_conjunction(predicates);
  if (!predicate) {
    return child;
  }
  auto predicate_oper = make_unique<PredicateLogicalOperator>(std::move(predicate));
  if (child) {
    predicate_oper->add_child(std::move(child));
  }
  return predicate_oper;
}

}  // namespace

RC LogicalPlanGenerator::create_plan(SelectStmt *select_stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  const vector<Table *> &tables = select_stmt->tables();
  if (tables.empty()) {
    return RC::INVALID_ARGUMENT;
  }

  // 把 WHERE 和各个 ON 条件拆成顶层 AND 的合取项，再按引用表尽早执行。
  vector<unique_ptr<Expression>> predicates;
  for (unique_ptr<Expression> &expression : select_stmt->where_predicates()) {
    split_conjunction(std::move(expression), predicates);
  }
  for (unique_ptr<Expression> &expression : select_stmt->join_predicates()) {
    split_conjunction(std::move(expression), predicates);
  }

  vector<vector<unique_ptr<Expression>>> table_predicates(tables.size());
  vector<vector<unique_ptr<Expression>>> join_predicates(tables.size());
  vector<unique_ptr<Expression>>         final_predicates;

  for (unique_ptr<Expression> &predicate : predicates) {
    set<int> referenced;
    bool     has_subquery = false;
    collect_referenced_tables(predicate.get(), tables, referenced, has_subquery);
    if (has_subquery) {
      // 子查询可能需要在完整的外层行上求值，先放在所有连接之上。
      final_predicates.emplace_back(std::move(predicate));
    } else if (referenced.empty()) {
      table_predicates[0].emplace_back(std::move(predicate));
    } else if (referenced.size() == 1) {
      table_predicates[*referenced.begin()].emplace_back(std::move(predicate));
    } else {
      join_predicates[*referenced.rbegin()].emplace_back(std::move(predicate));
    }
  }

  unique_ptr<LogicalOperator> oper;
  for (size_t i = 0; i < tables.size(); ++i) {
    auto table_get = make_unique<TableGetLogicalOperator>(tables[i], ReadWriteMode::READ_ONLY);
    table_get->set_predicates(std::move(table_predicates[i]));

    if (!oper) {
      oper = std::move(table_get);
    } else {
      auto join = make_unique<JoinLogicalOperator>();
      join->add_child(std::move(oper));
      join->add_child(std::move(table_get));
      oper = std::move(join);
    }

    if (!join_predicates[i].empty()) {
      oper = wrap_predicate(std::move(oper), join_predicates[i]);
    }
  }

  oper = wrap_predicate(std::move(oper), final_predicates);

  // GROUP BY 必须读取 WHERE/JOIN 之后的行，聚合表达式只在分组阶段之后可见。
  unique_ptr<LogicalOperator> group_by_oper;
  RC rc = create_group_by_plan(select_stmt, group_by_oper);
  if (OB_FAIL(rc)) {
    LOG_WARN("failed to create group by logical plan. rc=%s", strrc(rc));
    return rc;
  }
  if (group_by_oper) {
    group_by_oper->add_child(std::move(oper));
    oper = std::move(group_by_oper);
  }

  if (!select_stmt->order_by().empty()) {
    auto sort_oper = make_unique<SortLogicalOperator>(std::move(select_stmt->order_by()));
    sort_oper->add_child(std::move(oper));
    oper = std::move(sort_oper);
  }

  auto project_oper = make_unique<ProjectLogicalOperator>(std::move(select_stmt->query_expressions()));
  project_oper->add_child(std::move(oper));
  logical_operator = std::move(project_oper);
  return RC::SUCCESS;
}

RC LogicalPlanGenerator::create_plan(FilterStmt *filter_stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  RC                                  rc = RC::SUCCESS;
  vector<unique_ptr<Expression>> cmp_exprs;
  const vector<FilterUnit *>    &filter_units = filter_stmt->filter_units();
  for (const FilterUnit *filter_unit : filter_units) {
    const FilterObj &filter_obj_left  = filter_unit->left();
    const FilterObj &filter_obj_right = filter_unit->right();

    unique_ptr<Expression> left(filter_obj_left.is_attr
                                    ? static_cast<Expression *>(new FieldExpr(filter_obj_left.field))
                                    : static_cast<Expression *>(new ValueExpr(filter_obj_left.value)));

    unique_ptr<Expression> right(filter_obj_right.is_attr
                                     ? static_cast<Expression *>(new FieldExpr(filter_obj_right.field))
                                     : static_cast<Expression *>(new ValueExpr(filter_obj_right.value)));

    const bool null_operand =
        (left->type() == ExprType::VALUE && static_cast<ValueExpr *>(left.get())->get_value().is_null()) ||
        (right->type() == ExprType::VALUE && static_cast<ValueExpr *>(right.get())->get_value().is_null());
    const bool is_null_comp = (filter_unit->comp() == IS_NULL || filter_unit->comp() == IS_NOT_NULL);
    if (!null_operand && !is_null_comp && left->value_type() != right->value_type()) {
      auto left_to_right_cost = implicit_cast_cost(left->value_type(), right->value_type());
      auto right_to_left_cost = implicit_cast_cost(right->value_type(), left->value_type());
      if (left_to_right_cost <= right_to_left_cost && left_to_right_cost != INT32_MAX) {
        ExprType left_type = left->type();
        auto cast_expr = make_unique<CastExpr>(std::move(left), right->value_type());
        if (left_type == ExprType::VALUE) {
          Value left_val;
          if (OB_FAIL(rc = cast_expr->try_get_value(left_val)))
          {
            LOG_WARN("failed to get value from left child", strrc(rc));
            return rc;
          }
          left = make_unique<ValueExpr>(left_val);
        } else {
          left = std::move(cast_expr);
        }
      } else if (right_to_left_cost < left_to_right_cost && right_to_left_cost != INT32_MAX) {
        ExprType right_type = right->type();
        auto cast_expr = make_unique<CastExpr>(std::move(right), left->value_type());
        if (right_type == ExprType::VALUE) {
          Value right_val;
          if (OB_FAIL(rc = cast_expr->try_get_value(right_val)))
          {
            LOG_WARN("failed to get value from right child", strrc(rc));
            return rc;
          }
          right = make_unique<ValueExpr>(right_val);
        } else {
          right = std::move(cast_expr);
        }

      } else {
        rc = RC::UNSUPPORTED;
        LOG_WARN("unsupported cast from %s to %s", attr_type_to_string(left->value_type()), attr_type_to_string(right->value_type()));
        return rc;
      }
    }

    ComparisonExpr *cmp_expr = new ComparisonExpr(filter_unit->comp(), std::move(left), std::move(right));
    cmp_exprs.emplace_back(cmp_expr);
  }

  unique_ptr<PredicateLogicalOperator> predicate_oper;
  if (!cmp_exprs.empty()) {
    unique_ptr<ConjunctionExpr> conjunction_expr(new ConjunctionExpr(ConjunctionExpr::Type::AND, cmp_exprs));
    predicate_oper = unique_ptr<PredicateLogicalOperator>(new PredicateLogicalOperator(std::move(conjunction_expr)));
  }

  logical_operator = std::move(predicate_oper);
  return rc;
}

int LogicalPlanGenerator::implicit_cast_cost(AttrType from, AttrType to)
{
  if (from == to) {
    return 0;
  }
  return DataType::type_instance(from)->cast_cost(to);
}

RC LogicalPlanGenerator::create_plan(InsertStmt *insert_stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  logical_operator = make_unique<InsertLogicalOperator>(insert_stmt->table(), std::move(insert_stmt->rows()));
  return RC::SUCCESS;
}

RC LogicalPlanGenerator::add_write_scan(Table *table, FilterStmt *filter, LogicalOperator &parent)
{
  unique_ptr<LogicalOperator> predicate;
  RC rc = create_plan(filter, predicate);
  if (OB_FAIL(rc)) {
    return rc;
  }

  auto scan = make_unique<TableGetLogicalOperator>(table, ReadWriteMode::READ_WRITE);
  if (predicate) {
    predicate->add_child(std::move(scan));
    parent.add_child(std::move(predicate));
  } else {
    parent.add_child(std::move(scan));
  }
  return RC::SUCCESS;
}

RC LogicalPlanGenerator::create_plan(ExplainStmt *explain_stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  unique_ptr<LogicalOperator> child_oper;

  Stmt *child_stmt = explain_stmt->child();

  RC rc = create(child_stmt, child_oper);
  if (rc != RC::SUCCESS) {
    LOG_WARN("failed to create explain's child operator. rc=%s", strrc(rc));
    return rc;
  }

  logical_operator = unique_ptr<LogicalOperator>(new ExplainLogicalOperator);
  logical_operator->add_child(std::move(child_oper));
  return rc;
}

RC LogicalPlanGenerator::create_group_by_plan(SelectStmt *select_stmt, unique_ptr<LogicalOperator> &logical_operator)
{
  RC rc = RC::SUCCESS;
  vector<unique_ptr<Expression>> &group_by_expressions = select_stmt->group_by();
  vector<Expression *> aggregate_expressions;
  vector<unique_ptr<Expression>> &query_expressions = select_stmt->query_expressions();
  function<RC(unique_ptr<Expression>&)> collector = [&](unique_ptr<Expression> &expr) -> RC {
    RC rc = RC::SUCCESS;
    if (expr->type() == ExprType::AGGREGATION) {
      expr->set_pos(aggregate_expressions.size() + group_by_expressions.size());
      aggregate_expressions.push_back(expr.get());
    }
    rc = ExpressionIterator::iterate_child_expr(*expr, collector);
    return rc;
  };

  function<RC(unique_ptr<Expression>&)> bind_group_by_expr = [&](unique_ptr<Expression> &expr) -> RC {
    RC rc = RC::SUCCESS;
    for (size_t i = 0; i < group_by_expressions.size(); i++) {
      auto &group_by = group_by_expressions[i];
      if (expr->type() == ExprType::AGGREGATION) {
        break;
      } else if (expr->equal(*group_by)) {
        expr->set_pos(i);
        continue;
      } else {
        rc = ExpressionIterator::iterate_child_expr(*expr, bind_group_by_expr);
      }
    }
    return rc;
  };

 bool found_unbound_column = false;
  function<RC(unique_ptr<Expression>&)> find_unbound_column = [&](unique_ptr<Expression> &expr) -> RC {
    RC rc = RC::SUCCESS;
    if (expr->type() == ExprType::AGGREGATION) {
      // do nothing
    } else if (expr->pos() != -1) {
      // do nothing
    } else if (expr->type() == ExprType::FIELD) {
      found_unbound_column = true;
    }else {
      rc = ExpressionIterator::iterate_child_expr(*expr, find_unbound_column);
    }
    return rc;
  };
  

  for (unique_ptr<Expression> &expression : query_expressions) {
    bind_group_by_expr(expression);
  }

  for (unique_ptr<Expression> &expression : query_expressions) {
    find_unbound_column(expression);
  }

  // collect all aggregate expressions
  for (unique_ptr<Expression> &expression : query_expressions) {
    collector(expression);
  }

  // ORDER BY 也可以引用聚合结果，必须把其聚合表达式一起注册进分组输出。
  for (OrderByItem &item : select_stmt->order_by()) {
    rc = bind_group_by_expr(item.expression);
    if (OB_FAIL(rc)) {
      return rc;
    }
    rc = find_unbound_column(item.expression);
    if (OB_FAIL(rc)) {
      return rc;
    }
    rc = collector(item.expression);
    if (OB_FAIL(rc)) {
      return rc;
    }
  }

  if (group_by_expressions.empty() && aggregate_expressions.empty()) {
    // 既没有group by也没有聚合函数，不需要group by
    return RC::SUCCESS;
  }

  if (found_unbound_column) {
    LOG_WARN("column must appear in the GROUP BY clause or must be part of an aggregate function");
    return RC::INVALID_ARGUMENT;
  }

  // 如果只需要聚合，但是没有group by 语句，需要生成一个空的group by 语句

  auto group_by_oper = make_unique<GroupByLogicalOperator>(std::move(group_by_expressions),
                                                           std::move(aggregate_expressions));
  logical_operator = std::move(group_by_oper);
  return RC::SUCCESS;
}

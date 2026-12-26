#include "sql/operator/sort_physical_operator.h"

#include <algorithm>

#include "common/log/log.h"
#include "sql/expr/tuple.h"

using namespace std;

SortPhysicalOperator::SortPhysicalOperator(vector<OrderByItem> &&order_by) : order_by_(std::move(order_by)) {}

RC SortPhysicalOperator::open(Trx *trx)
{
  if (children_.size() != 1) {
    LOG_WARN("sort operator requires exactly one child");
    return RC::INTERNAL;
  }

  PhysicalOperator *child = children_.front().get();
  RC                rc    = child->open(trx);
  if (OB_FAIL(rc)) {
    return rc;
  }

  rows_.clear();
  current_row_ = 0;
  emitted_     = false;

  while (OB_SUCC(rc = child->next())) {
    Tuple *source = child->current_tuple();
    if (source == nullptr) {
      rc = RC::INTERNAL;
      break;
    }

    SortRow row;
    row.keys.reserve(order_by_.size());
    for (OrderByItem &item : order_by_) {
      Value key;
      rc = item.expression->get_value(*source, key);
      if (OB_FAIL(rc)) {
        break;
      }
      row.keys.emplace_back(std::move(key));
    }
    if (OB_FAIL(rc)) {
      break;
    }

    // RowTuple/NestedLoop 的 current_tuple 只在下一次 next 前有效，需要复制所有列。
    vector<TupleCellSpec> specs;
    vector<Value>         cells;
    const int             cell_num = source->cell_num();
    specs.reserve(cell_num);
    cells.reserve(cell_num);
    for (int i = 0; i < cell_num; ++i) {
      TupleCellSpec spec;
      Value         cell;
      rc = source->spec_at(i, spec);
      if (OB_FAIL(rc)) {
        break;
      }
      rc = source->cell_at(i, cell);
      if (OB_FAIL(rc)) {
        break;
      }
      specs.emplace_back(std::move(spec));
      cells.emplace_back(std::move(cell));
    }
    if (OB_FAIL(rc)) {
      break;
    }
    row.tuple.set_names(specs);
    row.tuple.set_cells(cells);
    rows_.emplace_back(std::move(row));
  }

  if (rc == RC::RECORD_EOF) {
    rc = RC::SUCCESS;
  }
  if (OB_FAIL(rc)) {
    rows_.clear();
    return rc;
  }

  stable_sort(rows_.begin(), rows_.end(), [this](const SortRow &a, const SortRow &b) {
    for (size_t i = 0; i < order_by_.size(); ++i) {
      int result = a.keys[i].compare(b.keys[i]);
      if (result == 0) {
        continue;
      }
      return order_by_[i].ascending ? result < 0 : result > 0;
    }
    return false;
  });

  return RC::SUCCESS;
}

RC SortPhysicalOperator::next()
{
  if (emitted_) {
    ++current_row_;
  }
  emitted_ = true;
  if (current_row_ >= rows_.size()) {
    return RC::RECORD_EOF;
  }
  return RC::SUCCESS;
}

RC SortPhysicalOperator::close()
{
  RC rc = children_.empty() ? RC::SUCCESS : children_.front()->close();
  rows_.clear();
  current_row_ = 0;
  emitted_     = false;
  return rc;
}

Tuple *SortPhysicalOperator::current_tuple()
{
  if (current_row_ >= rows_.size()) {
    return nullptr;
  }
  return &rows_[current_row_].tuple;
}

RC SortPhysicalOperator::tuple_schema(TupleSchema &schema) const
{
  return children_.empty() ? RC::SUCCESS : children_.front()->tuple_schema(schema);
}

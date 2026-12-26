#pragma once

#include "sql/expr/expression.h"
#include "sql/operator/physical_operator.h"

/**
 * @brief 物化排序：打开阶段读取并复制所有输入行及其排序键，再稳定排序。
 */
class SortPhysicalOperator : public PhysicalOperator
{
public:
  explicit SortPhysicalOperator(vector<OrderByItem> &&order_by);
  ~SortPhysicalOperator() override = default;

  PhysicalOperatorType type() const override { return PhysicalOperatorType::SORT; }
  string               name() const override { return "SORT"; }

  RC open(Trx *trx) override;
  RC next() override;
  RC close() override;
  Tuple *current_tuple() override;
  RC tuple_schema(TupleSchema &schema) const override;

private:
  struct SortRow
  {
    ValueListTuple       tuple;
    vector<Value>        keys;
  };

  vector<OrderByItem> order_by_;
  vector<SortRow>     rows_;
  size_t              current_row_ = 0;
  bool                emitted_     = false;
};

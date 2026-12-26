#pragma once

#include "sql/expr/expression.h"
#include "sql/operator/logical_operator.h"

/**
 * @brief 对下层算子的输出按一个或多个表达式排序。
 */
class SortLogicalOperator : public LogicalOperator
{
public:
  explicit SortLogicalOperator(vector<OrderByItem> &&order_by) : order_by_(std::move(order_by)) {}
  ~SortLogicalOperator() override = default;

  LogicalOperatorType type() const override { return LogicalOperatorType::SORT; }

  vector<OrderByItem>       &order_by() { return order_by_; }
  const vector<OrderByItem> &order_by() const { return order_by_; }

private:
  vector<OrderByItem> order_by_;
};

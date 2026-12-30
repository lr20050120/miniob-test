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
// Created by Wangyunlai on 2022/6/6.
//

#include "sql/stmt/select_stmt.h"
#include "common/lang/string.h"
#include "common/log/log.h"
#include "sql/stmt/filter_stmt.h"
#include "storage/db/db.h"
#include "storage/table/table.h"
#include "sql/parser/expression_binder.h"

using namespace std;
using namespace common;

SelectStmt::~SelectStmt()
{
  if (nullptr != filter_stmt_) {
    delete filter_stmt_;
    filter_stmt_ = nullptr;
  }
}

RC SelectStmt::create(Db *db, SelectSqlNode &select_sql, Stmt *&stmt,
    BinderContext *parent, SubqueryExpr *owner)
{
  if (nullptr == db) {
    LOG_WARN("invalid argument. db is null");
    return RC::INVALID_ARGUMENT;
  }

  BinderContext binder_context(parent, owner);

  // collect tables in `from` statement
  vector<Table *> tables;
  for (size_t i = 0; i < select_sql.relations.size(); i++) {
    const char *table_name = select_sql.relations[i].c_str();
    if (nullptr == table_name) {
      LOG_WARN("invalid argument. relation name is null. index=%d", i);
      return RC::INVALID_ARGUMENT;
    }

    Table *table = db->find_table(table_name);
    if (nullptr == table) {
      LOG_WARN("no such table. db=%s, table_name=%s", db->name(), table_name);
      return RC::SCHEMA_TABLE_NOT_EXIST;
    }

    binder_context.add_table(table);
    tables.push_back(table);
  }

  // collect query fields in `select` statement
  vector<unique_ptr<Expression>> bound_expressions;
  ExpressionBinder expression_binder(binder_context, db);
  
  for (unique_ptr<Expression> &expression : select_sql.expressions) {
    RC rc = expression_binder.bind_expression(expression, bound_expressions);
    if (OB_FAIL(rc)) {
      LOG_INFO("bind expression failed. rc=%s", strrc(rc));
      return rc;
    }
  }

  vector<unique_ptr<Expression>> group_by_expressions;
  for (unique_ptr<Expression> &expression : select_sql.group_by) {
    RC rc = expression_binder.bind_expression(expression, group_by_expressions);
    if (OB_FAIL(rc)) {
      LOG_INFO("bind expression failed. rc=%s", strrc(rc));
      return rc;
    }
  }

  vector<unique_ptr<Expression>> where_predicates;
  if (select_sql.where_expression) {
    RC rc = expression_binder.bind_expression(select_sql.where_expression, where_predicates);
    if (OB_FAIL(rc)) {
      LOG_WARN("failed to bind WHERE expression. rc=%s", strrc(rc));
      return rc;
    }
    if (where_predicates.size() != 1) {
      return RC::INVALID_ARGUMENT;
    }
  }

  vector<unique_ptr<Expression>> join_predicates;
  for (unique_ptr<Expression> &join_predicate : select_sql.join_predicates) {
    RC rc = expression_binder.bind_expression(join_predicate, join_predicates);
    if (OB_FAIL(rc)) {
      LOG_WARN("failed to bind JOIN predicate. rc=%s", strrc(rc));
      return rc;
    }
  }

  vector<OrderByItem> order_by;
  for (OrderBySqlNode &order_item : select_sql.order_by) {
    vector<unique_ptr<Expression>> bound_order_expr;
    RC rc = expression_binder.bind_expression(order_item.expression, bound_order_expr);
    if (OB_FAIL(rc)) {
      LOG_WARN("failed to bind ORDER BY expression. rc=%s", strrc(rc));
      return rc;
    }
    if (bound_order_expr.size() != 1) {
      return RC::INVALID_ARGUMENT;
    }
    OrderByItem item;
    item.expression = std::move(bound_order_expr.front());
    item.ascending  = order_item.ascending;
    order_by.emplace_back(std::move(item));
  }

  // everything alright
  SelectStmt *select_stmt = new SelectStmt();

  select_stmt->tables_.swap(tables);
  select_stmt->query_expressions_.swap(bound_expressions);
  select_stmt->filter_stmt_ = nullptr;
  select_stmt->group_by_.swap(group_by_expressions);
  select_stmt->where_predicates_.swap(where_predicates);
  select_stmt->join_predicates_.swap(join_predicates);
  select_stmt->order_by_.swap(order_by);
  stmt                      = select_stmt;
  return RC::SUCCESS;
}

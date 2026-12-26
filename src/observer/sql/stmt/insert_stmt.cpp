/* Copyright (c) 2021OceanBase and/or its affiliates. All rights reserved.
miniob is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
         http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

//
// Created by Wangyunlai on 2022/5/22.
//

#include "sql/stmt/insert_stmt.h"
#include "common/log/log.h"
#include "storage/db/db.h"
#include "storage/table/table.h"

RC InsertStmt::create(Db *db, InsertSqlNode &inserts, Stmt *&stmt)
{
  if (db == nullptr || inserts.rows.empty()) {
    return RC::INVALID_ARGUMENT;
  }
  Table *table = db->find_table(inserts.relation_name.c_str());
  if (table == nullptr) {
    return RC::SCHEMA_TABLE_NOT_EXIST;
  }

  const TableMeta &meta = table->table_meta();
  const size_t field_count = meta.field_num() - meta.sys_field_num();
  for (const auto &row : inserts.rows) {
    if (row.size() != field_count) {
      return RC::SCHEMA_FIELD_MISSING;
    }
  }
  stmt = new InsertStmt(table, std::move(inserts.rows));
  return RC::SUCCESS;
}

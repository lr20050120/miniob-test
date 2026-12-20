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
// Created by WangYunlai on 2021/6/9.
//

#include "sql/operator/insert_physical_operator.h"
#include "sql/stmt/insert_stmt.h"
#include "storage/table/table.h"
#include "storage/trx/trx.h"

using namespace std;

InsertPhysicalOperator::InsertPhysicalOperator(Table *table, vector<vector<Value>> &&rows)
    : table_(table), rows_(std::move(rows))
{}

RC InsertPhysicalOperator::open(Trx *trx)
{
  // Convert all rows before writing, so a bad value cannot leave a partial batch.
  vector<Record> records(rows_.size());
  for (size_t i = 0; i < rows_.size(); ++i) {
    RC rc = table_->make_record(rows_[i].size(), rows_[i].data(), records[i]);
    if (OB_FAIL(rc)) {
      return rc;
    }
  }

  RC check = table_->check_unique_keys(trx, records);
  if (OB_FAIL(check)) {
    return check;
  }

  for (size_t i = 0; i < records.size(); ++i) {
    RC rc = trx->insert_record(table_, records[i]);
    if (OB_FAIL(rc)) {
      // The default transaction manager has no undo log.
      if (trx->type() == TrxKit::VACUOUS) {
        while (i > 0) {
          RC undo = trx->delete_record(table_, records[--i]);
          if (OB_FAIL(undo)) {
            LOG_ERROR("Failed to undo batch insert: %s", strrc(undo));
          }
        }
      }
      return rc;
    }
  }
  return RC::SUCCESS;
}

RC InsertPhysicalOperator::next() { return RC::RECORD_EOF; }

RC InsertPhysicalOperator::close() { return RC::SUCCESS; }

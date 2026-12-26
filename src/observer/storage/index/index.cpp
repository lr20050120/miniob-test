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
// Created by wangyunlai.wyl on 2021/5/19.
//

#include "storage/index/index.h"
#include "storage/table/table.h"
#include "storage/trx/trx.h"

RC Index::init(const IndexMeta &index_meta, const FieldMeta &field_meta)
{
  index_meta_ = index_meta;
  field_meta_ = field_meta;
  return RC::SUCCESS;
}

RC Index::check_unique(Table &table, const char *key, Trx *trx, const RID *ignore)
{
  // 唯一索引不把 NULL 视为重复值。key 指向记录中的字段起始位置。
  const char *record_data = key - field_meta_.offset();
  if (table.table_meta().is_null(record_data, &field_meta_)) {
    return RC::SUCCESS;
  }

  const int len = field_meta_.len();
  unique_ptr<IndexScanner> scanner(create_scanner(key, len, true, key, len, true));
  if (!scanner) {
    return RC::INTERNAL;
  }

  RID rid;
  RC rc;
  while (OB_SUCC(rc = scanner->next_entry(&rid))) {
    if (ignore && *ignore == rid) {
      continue;
    }
    if (trx && trx->type() == TrxKit::MVCC) {
      Record existing;
      rc = table.get_record(rid, existing);
      if (OB_FAIL(rc)) {
        return rc;
      }
      rc = trx->visit_record(&table, existing, ReadWriteMode::READ_ONLY);
      if (rc == RC::RECORD_INVISIBLE) {
        continue;
      }
      if (OB_FAIL(rc)) {
        return rc;
      }
    }
    return RC::RECORD_DUPLICATE_KEY;
  }
  return rc == RC::RECORD_EOF ? RC::SUCCESS : rc;
}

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
// Created by Wangyunlai on 2021/5/12.
//

#pragma once

#include "common/sys/rc.h"
#include "common/lang/string.h"

#include "common/lang/vector.h"
#include "storage/field/field_meta.h"

class TableMeta;

namespace Json {
class Value;
}  // namespace Json

/**
 * @brief 描述一个索引
 * @ingroup Index
 * @details 一个索引包含了表的哪些字段，索引的名称等。
 * 如果以后实现了多种类型的索引，还需要记录索引的类型，对应类型的一些元数据等
 */
class IndexMeta
{
public:
  IndexMeta() = default;

  RC init(const char *name, const FieldMeta &field, bool unique = false);

public:
  const char *name() const;
  const char *field() const;

  RC init_columns(const char *name, const TableMeta &table, const vector<string> &names, bool unique);
  bool composite() const { return columns_.size() > 1; }
  bool contains(const FieldMeta &field) const;
  bool make_key(const TableMeta &table, const char *record, string &key) const;
  int key_length() const { return key_length_; }
  AttrType key_type() const { return composite() ? AttrType::CHARS : columns_.front().type(); }

  bool is_unique() const { return unique_; }

  void desc(ostream &os) const;

public:
  void      to_json(Json::Value &json_value) const;
  static RC from_json(const TableMeta &table, const Json::Value &json_value, IndexMeta &index);

protected:
  // Own the layout: TableMeta swaps its field vector after publishing an index.
  vector<FieldMeta> columns_;
  int key_length_ = 0;
  bool   unique_ = false;
  string name_;   // index's name
  string field_;  // field's name
};

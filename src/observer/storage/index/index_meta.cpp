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
// Created by Wangyunlai.wyl on 2021/5/18.
//

#include "storage/index/index_meta.h"
#include "common/lang/string.h"
#include "common/log/log.h"
#include "storage/field/field_meta.h"
#include "storage/table/table_meta.h"
#include "json/json.h"
#include <cstdint>
#include <cstring>
#include <limits>
#include <set>

const static Json::StaticString FIELD_NAME("name");
const static Json::StaticString FIELD_FIELD_NAME("field_name");

RC IndexMeta::init(const char *name, const FieldMeta &field, bool unique)
{
  if (common::is_blank(name)) {
    LOG_ERROR("Failed to init index, name is empty.");
    return RC::INVALID_ARGUMENT;
  }

  columns_ = {field};
  key_length_ = field.len();
  unique_ = unique;
  name_  = name;
  field_ = field.name();
  return RC::SUCCESS;
}

RC IndexMeta::init_columns(const char *name, const TableMeta &table, const vector<string> &names, bool unique)
{
  if (names.empty()) {
    return RC::INVALID_ARGUMENT;
  }
  std::set<string> seen;
  vector<FieldMeta> columns;
  int length = 0;
  for (const string &column : names) {
    const FieldMeta *f = table.field(column.c_str());
    if (!f) {
      return RC::SCHEMA_FIELD_NOT_EXIST;
    }
    if (!seen.insert(column).second || f->is_text() || f->len() <= 0) {
      return RC::INVALID_ARGUMENT;
    }
    if (names.size() > 1 && f->type() != AttrType::CHARS &&
        (f->len() != 4 || (f->type() != AttrType::INTS && f->type() != AttrType::DATES &&
                           f->type() != AttrType::FLOATS))) {
      return RC::INVALID_ARGUMENT;
    }
    if (f->len() > (std::numeric_limits<int>::max() / 2 - length)) {
      return RC::INVALID_ARGUMENT;
    }
    length += f->len();
    columns.push_back(*f);
  }
  RC rc = init(name, columns.front(), unique);
  if (rc == RC::SUCCESS && columns.size() > 1) {
    columns_.swap(columns);
    key_length_ = length * 2;
  }
  return rc;
}

bool IndexMeta::contains(const FieldMeta &field) const
{
  for (const FieldMeta &f : columns_) {
    if (f.field_id() == field.field_id()) {
      return true;
    }
  }
  return false;
}

// Fixed-width hex preserves byte order without embedded NULs in CHARS keys.
// A NULL component makes this record ineligible for the index.
bool IndexMeta::make_key(const TableMeta &table, const char *record, string &key) const
{
  key.clear();
  key.reserve(key_length_);
  constexpr char digits[] = "0123456789ABCDEF";
  auto append_byte = [&](unsigned char b) {
    key.push_back(digits[b >> 4]);
    key.push_back(digits[b & 15]);
  };
  for (const FieldMeta &f : columns_) {
    if (table.is_null(record, &f)) {
      return false;
    }
    const char *data = record + f.offset();
    if (!composite()) {
      key.assign(data, f.len());
    } else if (f.type() == AttrType::CHARS) {
      bool padding = false;
      for (int i = 0; i < f.len(); ++i) {
        padding = padding || data[i] == 0;
        append_byte(padding ? 0 : static_cast<unsigned char>(data[i]));
      }
    } else {
      uint32_t bits;
      memcpy(&bits, data, sizeof(bits));
      constexpr uint32_t sign = 0x80000000u;
      if (f.type() == AttrType::FLOATS) {
        if ((bits & ~sign) == 0) {
          bits = 0; // canonicalize negative zero
        }
        bits = (bits & sign) ? ~bits : (bits ^ sign);
      } else {
        bits ^= sign;
      }
      for (int shift = 24; shift >= 0; shift -= 8) {
        append_byte(static_cast<unsigned char>(bits >> shift));
      }
    }
  }
  return true;
}

void IndexMeta::to_json(Json::Value &json_value) const
{
  json_value["unique"]         = unique_;
  json_value[FIELD_NAME]       = name_;
  json_value[FIELD_FIELD_NAME] = field_;
  if (composite()) {
    for (const FieldMeta &f : columns_) {
      json_value["fields"].append(f.name());
    }
  }
}

RC IndexMeta::from_json(const TableMeta &table, const Json::Value &json_value, IndexMeta &index)
{
  const Json::Value &name_value  = json_value[FIELD_NAME];
  const Json::Value &field_value = json_value[FIELD_FIELD_NAME];
  if (!name_value.isString()) {
    LOG_ERROR("Index name is not a string. json value=%s", name_value.toStyledString().c_str());
    return RC::INTERNAL;
  }

  if (json_value.isMember("fields")) {
    const auto &fields = json_value["fields"];
    if (!fields.isArray() || fields.size() < 2) {
      return RC::INVALID_ARGUMENT;
    }
    vector<string> names;
    for (const auto &item : fields) {
      if (!item.isString()) {
        return RC::INVALID_ARGUMENT;
      }
      names.push_back(item.asString());
    }
    return index.init_columns(name_value.asCString(), table, names, json_value.get("unique", false).asBool());
  }

  if (!field_value.isString()) {
    LOG_ERROR("Field name of index [%s] is not a string. json value=%s",
        name_value.asCString(), field_value.toStyledString().c_str());
    return RC::INTERNAL;
  }

  const FieldMeta *field = table.field(field_value.asCString());
  if (nullptr == field) {
    LOG_ERROR("Deserialize index [%s]: no such field: %s", name_value.asCString(), field_value.asCString());
    return RC::SCHEMA_FIELD_MISSING;
  }

  return index.init(name_value.asCString(), *field, json_value.get("unique", false).asBool());
}

const char *IndexMeta::name() const { return name_.c_str(); }

const char *IndexMeta::field() const { return field_.c_str(); }

void IndexMeta::desc(ostream &os) const
{
  os << "index name=" << name_ << ", field=";
  for (size_t i = 0; i < columns_.size(); ++i) {
    os << (i ? "," : "") << columns_[i].name();
  }
}
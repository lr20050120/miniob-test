#pragma once

#include "common/type/data_type.h"

class DateType : public DataType
{
public:
  DateType() : DataType(AttrType::DATES) {}

  RC  set_value_from_str(Value &val, const string &data) const override;
  RC  to_string(const Value &val, string &result) const override;
  int compare(const Value &left, const Value &right) const override;
};

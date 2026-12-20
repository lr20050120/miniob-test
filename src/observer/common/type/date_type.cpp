#include "common/type/date_type.h"
#include "common/value.h"
#include <cstdio>

RC DateType::set_value_from_str(Value &val, const string &data) const
{
  // Accept YYYY-M-D with optional zero padding for month and day.
  size_t pos = 0;
  auto read_number = [&](int &number, size_t min_digits, size_t max_digits) {
    const size_t start = pos;
    number = 0;
    while (pos < data.size() && pos - start < max_digits && data[pos] >= '0' && data[pos] <= '9') {
      number = number * 10 + (data[pos++] - '0');
    }
    return pos - start >= min_digits;
  };

  int year, month, day;
  if (!read_number(year, 4, 4) || data[pos++] != '-' || !read_number(month, 1, 2) ||
      data[pos++] != '-' || !read_number(day, 1, 2) || pos != data.size() ||
      year == 0 || month < 1 || month > 12) {
    return RC::INVALID_ARGUMENT;
  }

  static constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
  if (day < 1 || day > days[month - 1] + (month == 2 && leap)) {
    return RC::INVALID_ARGUMENT;
  }

  val.set_int(year * 10000 + month * 100 + day);
  val.set_type(AttrType::DATES);
  return RC::SUCCESS;
}

RC DateType::to_string(const Value &val, string &result) const
{
  const int date = val.get_int();
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", date / 10000, date / 100 % 100, date % 100);
  result = buf;
  return RC::SUCCESS;
}

int DateType::compare(const Value &left, const Value &right) const
{
  return left.get_int() - right.get_int();
}

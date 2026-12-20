#include "sql/operator/update_physical_operator.h"
#include "storage/table/table.h"
#include "storage/trx/trx.h"
#include <algorithm>

RC UpdatePhysicalOperator::open(Trx *trx)
{
  if (children_.size() != 1) {
    return RC::INTERNAL;
  }
  auto &child = children_.front();
  RC rc = child->open(trx);
  if (OB_FAIL(rc)) {
    return rc;
  }

  // A scan can borrow page memory. Save owned copies before moving the cursor
  // and close the scanner before changing any of its index keys.
  vector<Record> records;
  while (OB_SUCC(rc = child->next())) {
    auto *tuple = static_cast<RowTuple *>(child->current_tuple());
    if (tuple == nullptr) {
      rc = RC::INTERNAL;
      break;
    }
    const Record &source = tuple->record();
    Record &record = records.emplace_back();
    rc = record.copy_data(source.data(), source.len());
    if (OB_FAIL(rc)) {
      break;
    }
    record.set_rid(source.rid());
    record.set_key(source.key());
  }
  RC close_rc = child->close();
  if (rc != RC::RECORD_EOF) {
    return rc;
  }
  if (OB_FAIL(close_rc)) {
    return close_rc;
  }

  for (Record &record : records) {
    Record updated = record;
    char *dest = updated.data() + field_->offset();
    memset(dest, 0, field_->len());
    if (value_.length() > 0) {
      memcpy(dest, value_.data(), std::min<int>(field_->len(), value_.length()));
    }
    rc = trx->update_record(table_, record, updated);
    if (OB_FAIL(rc)) {
      return rc;
    }
  }
  return RC::SUCCESS;
}

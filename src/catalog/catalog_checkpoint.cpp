//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// catalog_checkpoint.cpp
//
// Identification: src/catalog/catalog_checkpoint.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "catalog/catalog.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common/exception.h"

namespace bustub {
namespace {

constexpr char kCatalogMagic[4] = {'C', 'A', 'T', '1'};

void PutU32(std::vector<char> *out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

void PutString(std::vector<char> *out, const std::string &value) {
  PutU32(out, static_cast<std::uint32_t>(value.size()));
  out->insert(out->end(), value.begin(), value.end());
}

auto GetU32(const char *data, std::size_t size, std::size_t *offset, std::uint32_t *value) -> bool {
  if (*offset + 4 > size) {
    return false;
  }
  std::uint32_t result = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    result |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[*offset + shift / 8])) << shift;
  }
  *offset += 4;
  *value = result;
  return true;
}

auto GetString(const char *data, std::size_t size, std::size_t *offset, std::string *value) -> bool {
  std::uint32_t length = 0;
  if (!GetU32(data, size, offset, &length) || length > 4096 || *offset + length > size) {
    return false;
  }
  value->assign(data + *offset, length);
  *offset += length;
  return true;
}

}  // namespace

auto Catalog::SerializeCheckpoint(std::vector<char> *out) const -> bool {
  if (out == nullptr) {
    return false;
  }
  out->clear();
  out->insert(out->end(), kCatalogMagic, kCatalogMagic + sizeof(kCatalogMagic));
  PutU32(out, 1);
  PutU32(out, static_cast<std::uint32_t>(tables_.size()));
  for (const auto &[oid, table] : tables_) {
    (void)oid;
    PutString(out, table->name_);
    PutU32(out, static_cast<std::uint32_t>(table->table_->GetFirstPageId()));
    const auto &columns = table->schema_.GetColumns();
    PutU32(out, static_cast<std::uint32_t>(columns.size()));
    for (const auto &column : columns) {
      PutString(out, column.GetName());
      out->push_back(static_cast<char>(static_cast<std::uint8_t>(column.GetType())));
      PutU32(out, column.GetStorageSize());
    }
  }
  // Index root/header reopen is not yet reliable; keep index DDL rebuild path in the SQL state machine.
  PutU32(out, 0);
  for (const auto &[index_oid, index_info] : indexes_) {
    if (true) {
      return true;
    }
    (void)index_oid;
    if (index_info->index_type_ != IndexType::BPlusTreeIndex) {
      return false;
    }
    page_id_t header_page_id = INVALID_PAGE_ID;
    switch (index_info->key_size_) {
      case 4:
        header_page_id =
            dynamic_cast<BPlusTreeIndex<GenericKey<4>, RID, GenericComparator<4>> *>(index_info->index_.get())
                ->GetHeaderPageId();
        break;
      case 8:
        header_page_id =
            dynamic_cast<BPlusTreeIndex<GenericKey<8>, RID, GenericComparator<8>> *>(index_info->index_.get())
                ->GetHeaderPageId();
        break;
      case 16:
        header_page_id =
            dynamic_cast<BPlusTreeIndex<GenericKey<16>, RID, GenericComparator<16>> *>(index_info->index_.get())
                ->GetHeaderPageId();
        break;
      case 32:
        header_page_id =
            dynamic_cast<BPlusTreeIndex<GenericKey<32>, RID, GenericComparator<32>> *>(index_info->index_.get())
                ->GetHeaderPageId();
        break;
      case 64:
        header_page_id =
            dynamic_cast<BPlusTreeIndex<GenericKey<64>, RID, GenericComparator<64>> *>(index_info->index_.get())
                ->GetHeaderPageId();
        break;
      default:
        return false;
    }
    PutString(out, index_info->name_);
    PutString(out, index_info->table_name_);
    PutU32(out, static_cast<std::uint32_t>(index_info->is_primary_key_));
    PutU32(out, static_cast<std::uint32_t>(index_info->key_size_));
    PutU32(out, static_cast<std::uint32_t>(header_page_id));
    const auto key_attrs = index_info->index_->GetMetadata()->GetKeyAttrs();
    PutU32(out, static_cast<std::uint32_t>(key_attrs.size()));
    for (const auto attr : key_attrs) {
      PutU32(out, attr);
    }
  }
  return true;
}

auto Catalog::RestoreCheckpoint(const char *data, std::size_t size, std::string *error) -> bool {
  if (data == nullptr || size < sizeof(kCatalogMagic) + 8 ||
      std::memcmp(data, kCatalogMagic, sizeof(kCatalogMagic)) != 0) {
    if (error != nullptr) {
      *error = "bad catalog magic";
    }
    return false;
  }
  std::size_t offset = sizeof(kCatalogMagic);
  std::uint32_t version = 0;
  std::uint32_t table_count = 0;
  if (!GetU32(data, size, &offset, &version) || version != 1 || !GetU32(data, size, &offset, &table_count) ||
      table_count > 100000) {
    if (error != nullptr) {
      *error = "bad catalog header";
    }
    return false;
  }
  tables_.clear();
  table_names_.clear();
  indexes_.clear();
  index_names_.clear();
  for (std::uint32_t i = 0; i < table_count; i++) {
    std::string name;
    std::uint32_t root = 0;
    std::uint32_t column_count = 0;
    if (!GetString(data, size, &offset, &name) || !GetU32(data, size, &offset, &root) ||
        !GetU32(data, size, &offset, &column_count) || column_count > 10000) {
      if (error != nullptr) {
        *error = "bad table header";
      }
      return false;
    }
    std::vector<Column> columns;
    columns.reserve(column_count);
    for (std::uint32_t c = 0; c < column_count; c++) {
      std::string column_name;
      if (!GetString(data, size, &offset, &column_name) || offset >= size) {
        if (error != nullptr) {
          *error = "bad column header";
        }
        return false;
      }
      const auto type = static_cast<TypeId>(static_cast<std::uint8_t>(data[offset++]));
      std::uint32_t storage_size = 0;
      if (!GetU32(data, size, &offset, &storage_size)) {
        if (error != nullptr) {
          *error = "bad column size";
        }
        return false;
      }
      if (type == TypeId::VARCHAR || type == TypeId::VECTOR) {
        columns.emplace_back(std::move(column_name), type, storage_size);
      } else {
        columns.emplace_back(std::move(column_name), type);
      }
    }
    Schema schema{columns};
    const auto table_oid = next_table_oid_.fetch_add(1);
    auto table = std::make_unique<TableHeap>(bpm_, static_cast<page_id_t>(root));
    table->SetLogManager(log_manager_);
    auto meta = std::make_shared<TableInfo>(std::move(schema), name, std::move(table), table_oid);
    tables_.emplace(table_oid, std::move(meta));
    table_names_.emplace(name, table_oid);
    index_names_.emplace(name, std::unordered_map<std::string, index_oid_t>{});
  }
  std::uint32_t index_count = 0;
  if (!GetU32(data, size, &offset, &index_count) || index_count > 100000) {
    if (error != nullptr) {
      *error = "bad index count";
    }
    return false;
  }
  for (std::uint32_t i = 0; i < index_count; i++) {
    std::string index_name;
    std::string table_name;
    std::uint32_t is_primary = 0;
    std::uint32_t key_size = 0;
    std::uint32_t header = 0;
    std::uint32_t attr_count = 0;
    if (!GetString(data, size, &offset, &index_name) || !GetString(data, size, &offset, &table_name) ||
        !GetU32(data, size, &offset, &is_primary) || !GetU32(data, size, &offset, &key_size) ||
        !GetU32(data, size, &offset, &header) || !GetU32(data, size, &offset, &attr_count) || attr_count > 10000) {
      if (error != nullptr) {
        *error = "bad index header";
      }
      return false;
    }
    std::vector<std::uint32_t> key_attrs;
    key_attrs.reserve(attr_count);
    for (std::uint32_t a = 0; a < attr_count; a++) {
      std::uint32_t attr = 0;
      if (!GetU32(data, size, &offset, &attr)) {
        if (error != nullptr) {
          *error = "bad index attr";
        }
        return false;
      }
      key_attrs.push_back(attr);
    }
    auto table = GetTable(table_name);
    if (table == nullptr) {
      if (error != nullptr) {
        *error = "index table not found";
      }
      return false;
    }
    auto metadata = std::make_unique<IndexMetadata>(index_name, table_name, &table->schema_, key_attrs,
                                                    is_primary != 0);
    std::unique_ptr<Index> index;
    switch (key_size) {
      case 4:
        index = std::make_unique<BPlusTreeIndex<GenericKey<4>, RID, GenericComparator<4>>>(
            std::move(metadata), bpm_, static_cast<page_id_t>(header));
        break;
      case 8:
        index = std::make_unique<BPlusTreeIndex<GenericKey<8>, RID, GenericComparator<8>>>(
            std::move(metadata), bpm_, static_cast<page_id_t>(header));
        break;
      case 16:
        index = std::make_unique<BPlusTreeIndex<GenericKey<16>, RID, GenericComparator<16>>>(
            std::move(metadata), bpm_, static_cast<page_id_t>(header));
        break;
      case 32:
        index = std::make_unique<BPlusTreeIndex<GenericKey<32>, RID, GenericComparator<32>>>(
            std::move(metadata), bpm_, static_cast<page_id_t>(header));
        break;
      case 64:
        index = std::make_unique<BPlusTreeIndex<GenericKey<64>, RID, GenericComparator<64>>>(
            std::move(metadata), bpm_, static_cast<page_id_t>(header));
        break;
      default:
        return false;
    }
    const auto key_schema = *index->GetMetadata()->GetKeySchema();
    const auto index_oid = next_index_oid_.fetch_add(1);
    auto info = std::make_shared<IndexInfo>(key_schema, index_name, std::move(index), index_oid, table_name, key_size,
                                            is_primary != 0, IndexType::BPlusTreeIndex);
    indexes_.emplace(index_oid, std::move(info));
    index_names_[table_name].emplace(index_name, index_oid);
  }
  if (offset != size) {
    if (error != nullptr) {
      *error = "trailing catalog bytes";
    }
    return false;
  }
  return true;
}

}  // namespace bustub

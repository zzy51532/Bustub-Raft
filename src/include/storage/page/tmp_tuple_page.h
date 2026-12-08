//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// tmp_tuple_page.h
//
// Identification: src/include/storage/page/tmp_tuple_page.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include "storage/page/page.h"
#include "storage/table/tmp_tuple.h"
#include "storage/table/tuple.h"

namespace bustub {

// To pass the test cases for this class, you must follow the existing TmpTuplePage format and implement the
// existing functions exactly as they are! It may be helpful to look at TablePage.
// Remember that this task is optional, you get full credit if you finish the next task.

/**
 * TmpTuplePage format:
 *
 * Sizes are in bytes.
 * | PageId (4) | LSN (4) | FreeSpace (4) | (free space) | TupleSize2 | TupleData2 | TupleSize1 | TupleData1 |
 *
 * We choose this format because DeserializeExpression expects to read Size followed by Data.
 */
class TmpTuplePage : public Page {
 public:
  /**
   * 初始化页头。
   * 按上面的格式，FreeSpace 位于偏移 4 + 4 = 8（前 4 字节是 PageId，接着 4 字节是 LSN）。
   */
  void Init(page_id_t page_id, uint32_t page_size) {
    memcpy(GetData(), &page_id, sizeof(page_id_t));
    memset(GetData() + sizeof(page_id_t), 0, sizeof(lsn_t));  // LSN 字段，暂不使用
    memcpy(GetData() + sizeof(page_id_t) + sizeof(lsn_t), &page_size, sizeof(uint32_t));
  }

  auto GetTablePageId() -> page_id_t {
    page_id_t table_page_id;
    memcpy(&table_page_id, GetData(), sizeof(page_id_t));
    return table_page_id;
  }

  /** @return 当前空闲空间的起始偏移（也就是"已用空间"的上边界）。 */
  auto GetFreeSpace() -> uint32_t {
    uint32_t free_space;
    memcpy(&free_space, GetData() + sizeof(page_id_t) + sizeof(lsn_t), sizeof(uint32_t));
    return free_space;
  }

  /**
   * 把元组从页尾向前追加，并在数据前面写入它的长度，
   * 这样反序列化时可以"先读长度、再读数据"。
   * @return 放不下则返回 false
   */
  auto Insert(const Tuple &tuple, TmpTuple *out) -> bool {
    const uint32_t free_space = GetFreeSpace();
    const uint32_t needed = sizeof(uint32_t) + tuple.GetLength();
    if (free_space < needed) {
      return false;
    }
    const uint32_t offset = free_space - needed;
    tuple.SerializeTo(GetData() + offset);
    memcpy(GetData() + sizeof(page_id_t) + sizeof(lsn_t), &offset, sizeof(uint32_t));
    if (out != nullptr) {
      *out = TmpTuple(GetTablePageId(), offset);
    }
    return true;
  }

 private:
  static_assert(sizeof(page_id_t) == 4);
};

}  // namespace bustub

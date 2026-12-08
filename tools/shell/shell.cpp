//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// shell.cpp
//
// Identification: tools/shell/shell.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <iostream>
#include <string>
#include "binder/binder.h"
#include "common/bustub_instance.h"
#include "common/exception.h"
#include "common/util/string_util.h"
#include "concurrency/transaction.h"
#include "fmt/core.h"
#include "libfort/lib/fort.hpp"
#include "utf8proc/utf8proc.h"

#ifndef BUSTUB_NO_LINENOISE
#include "linenoise/linenoise.h"
#endif

auto GetWidthOfUtf8(const void *beg, const void *end, size_t *width) -> int {
  size_t computed_width = 0;
  utf8proc_ssize_t n;
  utf8proc_ssize_t size = static_cast<const char *>(end) - static_cast<const char *>(beg);
  auto pstring = static_cast<utf8proc_uint8_t const *>(beg);
  utf8proc_int32_t data;
  while ((n = utf8proc_iterate(pstring, size, &data)) > 0) {
    computed_width += utf8proc_charwidth(data);
    pstring += n;
    size -= n;
  }
  *width = computed_width;
  return 0;
}

// NOLINTNEXTLINE
auto main(int argc, char **argv) -> int {
  ft_set_u8strwid_func(&GetWidthOfUtf8);

  auto bustub = std::make_unique<bustub::BusTubInstance>("test.bustub");

  auto default_prompt = "bustub> ";
  auto emoji_prompt = "\U0001f6c1> ";  // the bathtub emoji
  bool use_emoji_prompt = false;
  // 没有 linenoise 时（Windows / BUSTUB_NO_LINENOISE）强制走非 TTY 的 getline 路径。
#ifdef BUSTUB_NO_LINENOISE
  bool disable_tty = true;
#else
  bool disable_tty = false;
#endif

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--emoji-prompt") == 0) {
      use_emoji_prompt = true;
      break;
    }
    if (strcmp(argv[i], "--disable-tty") == 0) {
      disable_tty = true;
      break;
    }
  }

  bustub->GenerateMockTable();

  if (bustub->buffer_pool_manager_ != nullptr) {
    bustub->GenerateTestTable();
  }

  bustub->EnableManagedTxn();

  std::cout << "Welcome to the BusTub shell! Type \\help to learn more." << std::endl << std::endl;

#ifndef BUSTUB_NO_LINENOISE
  if (!disable_tty) {
    linenoiseHistorySetMaxLen(1024);
    linenoiseSetMultiLine(1);
  }
#endif

  auto prompt = use_emoji_prompt ? emoji_prompt : default_prompt;

  while (true) {
    std::string query;
    bool first_line = true;
    while (true) {
      std::string context_prompt = prompt;
      auto *txn = bustub->CurrentManagedTxn();
      if (txn != nullptr) {
        if (txn->GetTransactionState() != bustub::TransactionState::RUNNING) {
          context_prompt =
              fmt::format("txn{} ({})> ", txn->GetTransactionIdHumanReadable(), txn->GetTransactionState());
        } else {
          context_prompt = fmt::format("txn{}> ", txn->GetTransactionIdHumanReadable());
        }
      }
      std::string line_prompt = first_line ? context_prompt : "... ";

      // 先用 linenoise 读一行（POSIX 交互式行编辑）；没有 linenoise 或禁用 TTY 时
      // 退化到 std::getline。两者语义一致，只差"续行连接符"（' ' vs '\n'）。
      std::string query_line;
      bool used_linenoise = false;
#ifndef BUSTUB_NO_LINENOISE
      if (!disable_tty) {
        char *query_c_str = linenoise(line_prompt.c_str());
        if (query_c_str == nullptr) {
          return 0;
        }
        query_line = query_c_str;
        linenoiseFree(query_c_str);
        used_linenoise = true;
      }
#endif
      if (!used_linenoise) {
        std::cout << line_prompt;
        if (!std::getline(std::cin, query_line)) {
          return 0;
        }
      }

      query += query_line;
      if (bustub::StringUtil::EndsWith(query, ";") || bustub::StringUtil::StartsWith(query, "\\")) {
        break;
      }
      query += used_linenoise ? " " : "\n";
      first_line = false;
    }

#ifndef BUSTUB_NO_LINENOISE
    if (!disable_tty) {
      linenoiseHistoryAdd(query.c_str());
    }
#endif

    try {
      auto writer = bustub::FortTableWriter();
      bustub->ExecuteSql(query, writer);
      for (const auto &table : writer.tables_) {
        std::cout << table << std::flush;
      }
    } catch (bustub::Exception &ex) {
      std::cerr << ex.what() << std::endl;
    }
  }

  return 0;
}

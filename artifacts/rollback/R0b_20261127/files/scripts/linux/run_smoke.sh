#!/usr/bin/env bash
# 在 WSL 里跑一组冒烟测试（编译 + ctest）
set -e
cd /root/bustub
cmake --build build-linux --target buffer_pool_manager_test b_plus_tree_insert_test trie_test lru_k_replacer_test -j16
ctest --test-dir build-linux -R 'BufferPoolManagerTest|BPlusTreeInsertTest|TrieTest|LRUKReplacerTest' --output-on-failure | tail -20

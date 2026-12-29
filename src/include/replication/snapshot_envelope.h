//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_envelope.h
//
// Identification: src/include/replication/snapshot_envelope.h
//
// 携带 CONFIG 的快照使用的版本化分块流封装。
//
// 现有 SnapshotChunkRequest 布局（64 KiB 分块、offset、chunk_crc、resume）
// 保持不变。成员模式下分块 payload 是一个流：
//   BSC2 | u16 version | u16 flags | i32 last_index | i32 last_term
//        | u32 config_bytes | u32 config_crc | u64 state_bytes
//        | CONFIG bytes | state.bin bytes
// 旧版（静态）快照仍发送原始 state.bin 字节，因此旧 follower 与旧测试看到的
// 流量逐字节一致。启用成员模式的 follower 会拒绝不带封装的流；旧 follower 遇到
// 无法理解的封装时状态机恢复失败（绝不会安装半配置的快照）。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace bustub::replication {

inline constexpr char kSnapshotEnvelopeMagic[] = "BSC2";
inline constexpr std::uint16_t kSnapshotEnvelopeVersion = 1;
inline constexpr std::size_t kSnapshotEnvelopeHeaderBytes = 32;
inline constexpr std::uint32_t kSnapshotEnvelopeMaxConfigBytes = 8U * 1024U * 1024U;

struct SnapshotEnvelopeHeader {
  int last_index{0};
  int last_term{0};
  std::uint32_t config_bytes{0};
  std::uint32_t config_crc{0};
  std::uint64_t state_bytes{0};
};

/** 序列化 32 字节的封装头。 */
auto EncodeSnapshotEnvelopeHeader(const SnapshotEnvelopeHeader &header) -> std::string;
/** 解码并校验 magic/version/flags 与大小上限。 */
auto DecodeSnapshotEnvelopeHeader(const char *data, std::size_t size, SnapshotEnvelopeHeader *header,
                                  std::string *error) -> bool;
/** 对照头部校验 CONFIG 的 CRC、解码结果及 index <= last_index。 */
auto ValidateSnapshotEnvelope(const SnapshotEnvelopeHeader &header, const std::string &config, std::string *error)
    -> bool;
/** 整份封装解析器（单元测试 / 小缓冲）：拆分 CONFIG 与 state 字节。 */
auto ParseSnapshotEnvelope(const std::string &envelope, SnapshotEnvelopeHeader *header, std::string *config,
                           std::string *state, std::string *error) -> bool;

/**
 * 流式提取暂存的 `incoming-<N>.part` 封装：把 state 后缀写入 `state_path`
 * 并返回 CONFIG 字节；全程校验。
 */
auto ExtractSnapshotEnvelopeFile(const std::string &envelope_path, const std::string &state_path, std::string *config,
                                 std::string *error) -> bool;

}  // namespace bustub::replication

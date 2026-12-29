//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_test.cpp
//
// 单元测试：membership config 编解码 golden bytes / CRC / 校验 /
// 保留前缀 / 三态推进规则 / snapshot envelope / CONFIG snapshot。
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/crc32.h"
#include "replication/membership.h"
#include "replication/snapshot_envelope.h"
#include "replication/snapshot_store.h"

namespace bustub::replication {

namespace {

auto ToHex(const std::string &bytes) -> std::string {
  std::string out;
  out.reserve(bytes.size() * 2);
  char buffer[4];
  for (const unsigned char c : bytes) {
    std::snprintf(buffer, sizeof(buffer), "%02x", c);
    out += buffer;
  }
  return out;
}

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_membership_test" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto GoldenConfig() -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  config.index = 0;
  config.term = 0;
  config.members.push_back(MembershipMember{0, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7000}});
  config.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"node.example", 7100}});
  return config;
}

auto BootstrapConfig() -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  config.members.push_back(MembershipMember{0, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7000}});
  config.members.push_back(MembershipMember{1, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7001}});
  config.members.push_back(MembershipMember{2, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7002}});
  return config;
}

auto WithLearner(const MembershipConfig &parent, int id, int index, int term) -> MembershipConfig {
  MembershipConfig next = parent;
  next.revision = parent.revision + 1;
  next.index = index;
  next.term = term;
  next.parent_revision = parent.revision;
  next.parent_index = parent.index;
  next.members.push_back(MembershipMember{id, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 7000 + id}});
  return NormalizeMembershipConfig(next);
}

auto ReadText(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

void WriteBytes(const std::string &path, const char *data, std::size_t size) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(data, static_cast<std::streamsize>(size));
}

}  // namespace

TEST(MembershipTest, CodecGoldenBytesAndRoundTrip) {
  const auto config = GoldenConfig();
  const std::string bytes = EncodeMembershipConfig(config);
  EXPECT_EQ(ToHex(bytes),
            "424d43310100000001000000000000000000000000000000000000000200000000000000000009003132372e302e302e31581b0000"
            "6400000001000c006e6f64652e6578616d706c65bc1b000000000000b61fcc2d");
  MembershipConfig decoded;
  std::string error;
  ASSERT_TRUE(DecodeMembershipConfig(bytes, &decoded, &error)) << error;
  EXPECT_EQ(decoded.revision, 1);
  EXPECT_EQ(decoded.members.size(), 2U);
  ASSERT_EQ(decoded.VoterIds().size(), 1U);
  EXPECT_EQ(decoded.VoterIds()[0], 0);
  ASSERT_EQ(decoded.LearnerIds().size(), 1U);
  EXPECT_EQ(decoded.LearnerIds()[0], 100);
  EXPECT_TRUE(decoded.IsVoter(0));
  EXPECT_TRUE(decoded.IsLearner(100));
  EXPECT_FALSE(decoded.IsMember(7));
  EXPECT_EQ(EncodeMembershipConfig(decoded), bytes);
  // 规范化：乱序 members 编码出相同规范字节。
  MembershipConfig shuffled = config;
  std::swap(shuffled.members[0], shuffled.members[1]);
  EXPECT_EQ(EncodeMembershipConfig(shuffled), bytes);
}

TEST(MembershipTest, CrcAndCorruptionRejected) {
  std::string bytes = EncodeMembershipConfig(GoldenConfig());
  MembershipConfig decoded;
  std::string error;
  std::string bad_crc = bytes;
  bad_crc.back() = static_cast<char>(bad_crc.back() ^ 0x5A);
  EXPECT_FALSE(DecodeMembershipConfig(bad_crc, &decoded, &error));
  EXPECT_NE(error.find("crc"), std::string::npos) << error;
  std::string bad_body = bytes;
  bad_body[20] = static_cast<char>(bad_body[20] ^ 0x01);
  EXPECT_FALSE(DecodeMembershipConfig(bad_body, &decoded, &error));
  std::string bad_magic = bytes;
  bad_magic[0] = 'X';
  EXPECT_FALSE(DecodeMembershipConfig(bad_magic, &decoded, &error));
  EXPECT_FALSE(DecodeMembershipConfig(bytes.substr(0, 10), &decoded, &error));
  EXPECT_FALSE(DecodeMembershipConfig(bytes + "trailing", &decoded, &error));
}

TEST(MembershipTest, StructuralValidationAndLearnerOnlyRule) {
  MembershipConfig config;
  std::string error;
  config.revision = 1;
  EXPECT_FALSE(ValidateMembershipConfig(config, &error));  // 必须至少一个 voter
  config = BootstrapConfig();
  EXPECT_TRUE(ValidateMembershipConfig(config, &error)) << error;
  MembershipConfig joint = config;
  joint.joint = true;
  EXPECT_FALSE(ValidateMembershipConfig(joint, &error));
  EXPECT_NE(error.find("joint"), std::string::npos);
  MembershipConfig no_voter = config;
  no_voter.members[0].role = MemberRole::kLearner;
  no_voter.members[1].role = MemberRole::kLearner;
  no_voter.members[2].role = MemberRole::kLearner;
  EXPECT_FALSE(ValidateMembershipConfig(no_voter, &error));
  MembershipConfig duplicate = config;
  duplicate.members[1].id = 0;
  EXPECT_FALSE(ValidateMembershipConfig(duplicate, &error));
  MembershipConfig bad_port = config;
  bad_port.members[0].endpoint.port = 0;
  EXPECT_FALSE(ValidateMembershipConfig(bad_port, &error));

  const auto next = WithLearner(config, 100, 5, 2);
  EXPECT_TRUE(ValidateMembershipConfig(next, &error)) << error;
  EXPECT_TRUE(ValidateLearnerOnlyChange(config, next, &error)) << error;
  MembershipConfig changed_voter = next;
  changed_voter.members[0].endpoint.port += 1;
  EXPECT_FALSE(ValidateLearnerOnlyChange(config, changed_voter, &error));
  MembershipConfig removed = next;
  removed.members.pop_back();
  EXPECT_FALSE(ValidateLearnerOnlyChange(config, removed, &error));
  // 移除已存在的 learner 是合法的仅 learner simple 变更。
  MembershipConfig learner_removed = next;
  learner_removed.revision = next.revision + 1;
  learner_removed.index = 6;
  learner_removed.parent_revision = next.revision;
  learner_removed.parent_index = next.index;
  learner_removed.members.pop_back();
  EXPECT_TRUE(ValidateMembershipConfig(learner_removed, &error)) << error;
  EXPECT_TRUE(ValidateLearnerOnlyChange(next, learner_removed, &error)) << error;
  EXPECT_FALSE(learner_removed.IsMember(100));
  MembershipConfig wrong_rev = next;
  wrong_rev.revision += 1;
  EXPECT_FALSE(ValidateLearnerOnlyChange(config, wrong_rev, &error));
}

TEST(MembershipTest, AdvanceRulesAndEntryPrefix) {
  const auto bootstrap = BootstrapConfig();
  const auto next = WithLearner(bootstrap, 100, 7, 3);
  MembershipConfig out;
  std::string error;
  EXPECT_TRUE(AdvanceMembershipConfig(bootstrap, next, 7, 3, &out, &error)) << error;
  EXPECT_EQ(out.revision, 2);
  EXPECT_FALSE(AdvanceMembershipConfig(bootstrap, next, 8, 3, &out, &error));  // index 不符
  EXPECT_FALSE(AdvanceMembershipConfig(bootstrap, next, 7, 4, &out, &error));  // term 不符
  MembershipConfig wrong_parent = next;
  wrong_parent.parent_index = 6;
  EXPECT_FALSE(AdvanceMembershipConfig(bootstrap, wrong_parent, 7, 3, &out, &error));
  // 空盘节点首次采纳：允许 parent_index=0 的首个配置；parent_index>0 拒绝。
  MembershipConfig empty;
  EXPECT_TRUE(AdvanceMembershipConfig(empty, next, 7, 3, &out, &error)) << error;
  MembershipConfig later = WithLearner(next, 101, 9, 3);
  EXPECT_FALSE(AdvanceMembershipConfig(empty, later, 9, 3, &out, &error));
  EXPECT_TRUE(AdvanceMembershipConfig(next, later, 9, 3, &out, &error)) << error;

  const std::string entry = EncodeMembershipEntry(next);
  EXPECT_TRUE(IsMembershipEntryPayload(entry));
  EXPECT_FALSE(IsMembershipEntryPayload("k=v"));
  EXPECT_FALSE(IsMembershipEntryPayload(""));
  MembershipConfig decoded;
  EXPECT_TRUE(DecodeMembershipEntry(entry, &decoded, &error)) << error;
  EXPECT_EQ(decoded.revision, 2);
  EXPECT_FALSE(DecodeMembershipEntry("plain-payload", &decoded, &error));
  std::string host;
  int port = 0;
  EXPECT_TRUE(ParseHostPort("127.0.0.1:7000", &host, &port));
  EXPECT_EQ(host, "127.0.0.1");
  EXPECT_EQ(port, 7000);
  EXPECT_FALSE(ParseHostPort("127.0.0.1", &host, &port));
  EXPECT_FALSE(ParseHostPort("127.0.0.1:99999", &host, &port));
  EXPECT_FALSE(ParseHostPort(":7000", &host, &port));
  EXPECT_EQ(FormatEndpoint(ReplicaEndpoint{"node.example", 7100}), "node.example:7100");
}

TEST(MembershipTest, SnapshotEnvelopeRoundTripAndRejectsCorruption) {
  const auto config = WithLearner(BootstrapConfig(), 100, 9, 4);
  const std::string config_bytes = EncodeMembershipConfig(config);
  const std::string state(200000, 's');
  SnapshotEnvelopeHeader header;
  header.last_index = 50;
  header.last_term = 4;
  header.config_bytes = static_cast<std::uint32_t>(config_bytes.size());
  header.config_crc = Crc32(config_bytes.data(), config_bytes.size());
  header.state_bytes = state.size();
  const std::string envelope = EncodeSnapshotEnvelopeHeader(header) + config_bytes + state;
  SnapshotEnvelopeHeader parsed;
  std::string parsed_config;
  std::string parsed_state;
  std::string error;
  ASSERT_TRUE(ParseSnapshotEnvelope(envelope, &parsed, &parsed_config, &parsed_state, &error)) << error;
  EXPECT_EQ(parsed.last_index, 50);
  EXPECT_EQ(parsed_config, config_bytes);
  EXPECT_EQ(parsed_state, state);

  std::string bad = envelope;
  bad[0] = 'X';
  EXPECT_FALSE(ParseSnapshotEnvelope(bad, nullptr, nullptr, nullptr, &error));
  bad = envelope;
  bad[kSnapshotEnvelopeHeaderBytes + 3] = static_cast<char>(bad[kSnapshotEnvelopeHeaderBytes + 3] ^ 0x11);
  EXPECT_FALSE(ParseSnapshotEnvelope(bad, nullptr, nullptr, nullptr, &error));
  EXPECT_FALSE(ParseSnapshotEnvelope(envelope.substr(0, envelope.size() - 1), nullptr, nullptr, nullptr, &error));
  // 语义：CONFIG 的 index 不能超过快照 last_index。
  SnapshotEnvelopeHeader early = header;
  early.last_index = 5;
  EXPECT_FALSE(ValidateSnapshotEnvelope(early, config_bytes, &error));
  EXPECT_NE(error.find("newer"), std::string::npos) << error;

  const auto dir = TempDir("envelope_extract");
  const auto env_path = (std::filesystem::path(dir) / "incoming-50.part").string();
  const auto state_path = env_path + ".state";
  WriteBytes(env_path, envelope.data(), envelope.size());
  std::string extracted_config;
  ASSERT_TRUE(ExtractSnapshotEnvelopeFile(env_path, state_path, &extracted_config, &error)) << error;
  EXPECT_EQ(extracted_config, config_bytes);
  EXPECT_EQ(ReadText(state_path), state);
}

TEST(MembershipTest, SnapshotStoreLegacyBytesUnchangedAndConfigGeneration) {
  const auto dir = TempDir("store");
  SnapshotStore store(dir);
  store.SetKeepGenerations(4);
  std::string error;
  const std::vector<char> state(1024, 'a');
  ASSERT_TRUE(store.Save(10, 2, state, &error)) << error;
  const auto legacy_manifest = ReadText((std::filesystem::path(dir) / "snap-10" / "MANIFEST").string());
  EXPECT_NE(legacy_manifest.find("version=2\n"), std::string::npos);
  EXPECT_EQ(legacy_manifest.find("config_bytes"), std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dir) / "snap-10" / "CONFIG"));

  const auto config = WithLearner(BootstrapConfig(), 100, 5, 2);
  const std::string config_bytes = EncodeMembershipConfig(config);
  const std::vector<char> config_vec(config_bytes.begin(), config_bytes.end());
  const std::vector<char> state2(2048, 'b');
  ASSERT_TRUE(store.SaveWithConfig(20, 3, state2, config_vec, &error)) << error;
  const auto manifest20 = ReadText((std::filesystem::path(dir) / "snap-20" / "MANIFEST").string());
  EXPECT_NE(manifest20.find("version=3\n"), std::string::npos);
  EXPECT_NE(manifest20.find("config_bytes="), std::string::npos);
  EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(dir) / "snap-20" / "CONFIG"));

  int index = 0;
  int term = 0;
  std::vector<char> loaded_state;
  std::vector<char> loaded_config;
  bool has_config = false;
  ASSERT_TRUE(store.LoadWithConfig(&index, &term, &loaded_state, &loaded_config, &has_config, &error)) << error;
  EXPECT_EQ(index, 20);
  EXPECT_EQ(term, 3);
  EXPECT_TRUE(has_config);
  EXPECT_EQ(loaded_state, state2);
  EXPECT_EQ(std::string(loaded_config.begin(), loaded_config.end()), config_bytes);
  ASSERT_TRUE(store.Load(&index, &term, &loaded_state, &error)) << error;
  EXPECT_EQ(index, 20);
  std::string config_path;
  std::uint64_t config_size = 0;
  std::uint32_t config_crc = 0;
  ASSERT_TRUE(store.LatestConfig(&config_path, &config_size, &config_crc, &error)) << error;
  EXPECT_EQ(config_size, config_bytes.size());
  EXPECT_EQ(config_crc, Crc32(config_bytes.data(), config_bytes.size()));
  EXPECT_EQ(ReadText(config_path), config_bytes);
}

TEST(MembershipTest, SnapshotStoreStreamingConfigAndCorruptFallback) {
  const auto dir = TempDir("store_fallback");
  SnapshotStore store(dir);
  store.SetKeepGenerations(2);
  std::string error;
  const auto config = WithLearner(BootstrapConfig(), 100, 5, 2);
  const std::string config_bytes = EncodeMembershipConfig(config);
  const auto config_path = (std::filesystem::path(dir) / "source.config").string();
  WriteBytes(config_path, config_bytes.data(), config_bytes.size());
  const auto state_file = (std::filesystem::path(dir) / "source.state").string();
  const std::string state_text(4096, 'c');
  WriteBytes(state_file, state_text.data(), state_text.size());
  const std::vector<char> config_vec(config_bytes.begin(), config_bytes.end());
  ASSERT_TRUE(store.SaveFromFileWithConfig(20, 3, state_file, config_vec, &error)) << error;
  ASSERT_TRUE(store.SaveWithConfig(30, 3, std::vector<char>(128, 'd'), config_vec, &error)) << error;
  // 损坏最新代的 CONFIG：Load 必须失败，SelectLatestValid 回退到 20 且带 config。
  const auto bad_config = (std::filesystem::path(dir) / "snap-30" / "CONFIG").string();
  std::string corrupt = config_bytes;
  corrupt[10] = static_cast<char>(corrupt[10] ^ 0x7F);
  WriteBytes(bad_config, corrupt.data(), corrupt.size());
  std::vector<char> loaded_state;
  std::vector<char> loaded_config;
  bool has_config = false;
  int index = 0;
  int term = 0;
  EXPECT_FALSE(store.LoadWithConfig(&index, &term, &loaded_state, &loaded_config, &has_config, &error));
  SnapshotSelection selection;
  ASSERT_TRUE(store.SelectLatestValid(&selection, &error)) << error;
  EXPECT_EQ(selection.last_index, 20);
  EXPECT_TRUE(selection.has_config);
  EXPECT_EQ(selection.generations_rejected, 1U);
  EXPECT_EQ(ReadText(selection.config_path), config_bytes);
  // 语义校验：CONFIG.index 大于快照 last_index 的代不可读。
  const auto dir2 = TempDir("store_semantic");
  SnapshotStore store2(dir2);
  MembershipConfig future = config;
  future.index = 41;
  const std::string future_bytes = EncodeMembershipConfig(future);
  const std::vector<char> future_vec(future_bytes.begin(), future_bytes.end());
  ASSERT_TRUE(store2.SaveWithConfig(40, 3, std::vector<char>(16, 'e'), future_vec, &error)) << error;
  EXPECT_FALSE(store2.LoadWithConfig(&index, &term, &loaded_state, &loaded_config, &has_config, &error));
  EXPECT_NE(error.find("newer"), std::string::npos) << error;
}

namespace {

/** 稳定 simple config：voters {0,1,2} + learners {100,101}；rev3 index8 term2。 */
auto StableThreeWithTwoLearners() -> MembershipConfig {
  const auto base = BootstrapConfig();
  const auto one = WithLearner(base, 100, 5, 2);
  return WithLearner(one, 101, 8, 2);
}

}  // namespace

TEST(MembershipTest, JointCodecGoldenRoundTripAndCrc) {
  // GoldenConfig：voter 0、learner 100（rev1 index0 term0）。promote 100 -> joint C_old,new。
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(GoldenConfig(), {100}, 5, 2, &joint, &error)) << error;
  EXPECT_TRUE(joint.joint);
  EXPECT_EQ(joint.revision, 2);
  EXPECT_EQ(joint.index, 5);
  EXPECT_EQ(joint.term, 2);
  EXPECT_EQ(joint.parent_revision, 1);
  EXPECT_EQ(joint.parent_index, 0);
  EXPECT_EQ(joint.members, GoldenConfig().members);  // 旧 core 不变
  EXPECT_EQ(joint.next_voters, (std::vector<int>{0, 100}));
  EXPECT_TRUE(joint.next_learners.empty());
  const std::string bytes = EncodeMembershipConfig(joint);
  EXPECT_EQ(ToHex(bytes),
            "424d43310200010002000000050000000200000001000000000000000200000000000000000009003132372e302e302e31"
            "581b00006400000001000c006e6f64652e6578616d706c65bc1b00000200000000000000640000000000000075c9dbac");

  MembershipConfig decoded;
  ASSERT_TRUE(DecodeMembershipConfig(bytes, &decoded, &error)) << error;
  EXPECT_TRUE(decoded.joint);
  EXPECT_EQ(decoded.members, joint.members);
  EXPECT_EQ(decoded.next_voters, joint.next_voters);
  EXPECT_TRUE(decoded.next_learners.empty());
  EXPECT_TRUE(decoded.IsVoter(100));  // 被 promote 的 learner 是实际生效的 voter
  EXPECT_FALSE(decoded.IsLearner(100));
  EXPECT_EQ(decoded.VoterIds(), (std::vector<int>{0, 100}));
  EXPECT_EQ(decoded.NewVoterIds(), (std::vector<int>{0, 100}));
  EXPECT_TRUE(decoded.OldLearnerIds() == std::vector<int>{100});  // 旧 core 仍记录其 learner 角色
  EXPECT_EQ(EncodeMembershipConfig(decoded), bytes);

  // CRC 也覆盖 version-2 扩展部分。
  std::string bad_crc = bytes;
  bad_crc.back() = static_cast<char>(bad_crc.back() ^ 0x33);
  EXPECT_FALSE(DecodeMembershipConfig(bad_crc, &decoded, &error));
  EXPECT_NE(error.find("crc"), std::string::npos) << error;
  std::string bad_body = bytes;
  bad_body[24] = static_cast<char>(bad_body[24] ^ 0x01);
  EXPECT_FALSE(DecodeMembershipConfig(bad_body, &decoded, &error));
  // 标记为 joint 却声称 version 1 的数据块会被拒绝（version 1 没有 joint config）。
  std::string old_version = bytes;
  old_version[4] = 1;
  old_version[5] = 0;
  EXPECT_FALSE(DecodeMembershipConfig(old_version, &decoded, &error));
  EXPECT_NE(error.find("version 2"), std::string::npos) << error;

  // 携带非空 new-learner 列表的 joint（3 -> 4 部分 promote）可往返编解码。
  MembershipConfig stable = StableThreeWithTwoLearners();
  MembershipConfig partial;
  ASSERT_TRUE(MakeJointConfig(stable, {100}, 9, 3, &partial, &error)) << error;
  ASSERT_EQ(partial.next_voters, (std::vector<int>{0, 1, 2, 100}));
  ASSERT_EQ(partial.next_learners, (std::vector<int>{101}));
  const std::string partial_bytes = EncodeMembershipConfig(partial);
  MembershipConfig partial_decoded;
  ASSERT_TRUE(DecodeMembershipConfig(partial_bytes, &partial_decoded, &error)) << error;
  EXPECT_EQ(partial_decoded.next_voters, partial.next_voters);
  EXPECT_EQ(partial_decoded.next_learners, partial.next_learners);
  EXPECT_EQ(partial_decoded.NewLearnerIds(), (std::vector<int>{101}));
  EXPECT_TRUE(partial_decoded.IsVoter(100));
  EXPECT_TRUE(partial_decoded.IsLearner(101));
  EXPECT_FALSE(partial_decoded.IsVoter(101));
  EXPECT_EQ(EncodeMembershipConfig(partial_decoded), partial_bytes);

  // simple config 仍按 version 1 编码（见上方既有 golden 测试）；
  // 携带 next-core id 的非 joint config 会被校验拒绝。
  MembershipConfig stray = stable;
  stray.next_voters = {100};
  EXPECT_FALSE(ValidateMembershipConfig(stray, &error));
  EXPECT_NE(error.find("next core"), std::string::npos) << error;
}

TEST(MembershipTest, JointChangeAndCNewValidationRules) {
  const auto stable = StableThreeWithTwoLearners();
  std::string error;
  ASSERT_TRUE(ValidateMembershipConfig(stable, &error)) << error;
  MembershipConfig joint;
  ASSERT_TRUE(MakeJointConfig(stable, {100}, 9, 3, &joint, &error)) << error;
  EXPECT_TRUE(ValidateMembershipConfig(joint, &error)) << error;
  EXPECT_TRUE(ValidateJointChange(stable, joint, &error)) << error;
  EXPECT_EQ(joint.revision, 4);
  EXPECT_EQ(joint.parent_revision, 3);
  EXPECT_EQ(joint.parent_index, 8);
  EXPECT_EQ(joint.next_voters, (std::vector<int>{0, 1, 2, 100}));
  EXPECT_EQ(joint.next_learners, (std::vector<int>{101}));

  // 新 voter 必须已存在于旧 core 中（且角色为 learner）。
  {
    MembershipConfig bad = joint;
    bad.next_voters.push_back(999);
    bad = NormalizeMembershipConfig(bad);
    EXPECT_FALSE(ValidateMembershipConfig(bad, &error));
  }
  {
    // 非成员无法被夹带进新 core。
    MembershipConfig bad = joint;
    bad.next_voters = {0, 1, 2, 100, 999};
    EXPECT_FALSE(ValidateMembershipConfig(bad, &error));
  }
  // 现有 endpoint 不可变：旧 core 变更或 C_new endpoint 变更都会被拒绝。
  {
    MembershipConfig bad = joint;
    bad.members[1].endpoint.port += 1;
    EXPECT_FALSE(ValidateJointChange(stable, bad, &error));
  }
  {
    MembershipConfig all;
    ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 9, 3, &all, &error)) << error;
    MembershipConfig c_new;
    ASSERT_TRUE(MakeNewConfigFromJoint(all, 10, 3, &c_new, &error)) << error;
    MembershipConfig bad = c_new;
    bad.members[1].endpoint.port += 1;
    EXPECT_FALSE(ValidateJointNewChange(all, bad, &error));
    EXPECT_NE(error.find("endpoint"), std::string::npos) << error;
  }
  // 在新 core 中 voter 不能降级为 learner。
  {
    MembershipConfig bad = joint;
    bad.members[0].role = MemberRole::kLearner;  // 旧 voter 0 被重新标记为 learner
    EXPECT_FALSE(ValidateJointChange(stable, bad, &error));
  }
  // 旧 voter 可以离开新 core（remove/replace）。移除 voter 0 的同时
  // 添加 learner 100 的 joint 是合法的 replace 风格转换。
  {
    MembershipConfig replace_style = joint;
    replace_style.next_voters = {1, 2, 100};  // 旧 voter 0 被移除，learner 100 被 promote
    replace_style.next_learners = {101};
    EXPECT_TRUE(ValidateMembershipConfig(replace_style, &error)) << error;
    EXPECT_TRUE(ValidateJointChange(stable, replace_style, &error)) << error;
    EXPECT_TRUE(replace_style.IsVoter(100));
    EXPECT_TRUE(replace_style.IsVoter(0));  // joint 阶段旧侧仍然计数
    EXPECT_FALSE(replace_style.IsLearner(0));
    EXPECT_EQ(std::find(replace_style.next_voters.begin(), replace_style.next_voters.end(), 0),
              replace_style.next_voters.end());
  }
  // 空操作 joint（新旧 voters 与 learners 完全相同）会被拒绝。
  {
    MembershipConfig bad = stable;
    bad.revision = stable.revision + 1;
    bad.index = 9;
    bad.term = 3;
    bad.parent_revision = stable.revision;
    bad.parent_index = stable.index;
    bad.joint = true;
    bad.next_voters = stable.VoterIds();
    bad.next_learners = stable.LearnerIds();
    EXPECT_TRUE(ValidateMembershipConfig(bad, &error)) << error;  // 结构上是合法 joint
    EXPECT_FALSE(ValidateJointChange(stable, bad, &error));
    EXPECT_NE(error.find("must change voters or learners"), std::string::npos) << error;
  }
  // voter 不能降级为 learner，且 learner 不能同时出现在新两侧中。
  {
    MembershipConfig bad = joint;
    bad.next_learners = {0, 101};  // 旧 voter 0 被降级 + 101 保留；next_voters 缺少 0
    bad.next_voters = {1, 2, 100};
    bad = NormalizeMembershipConfig(bad);
    EXPECT_FALSE(ValidateMembershipConfig(bad, &error));
    EXPECT_NE(error.find("demote"), std::string::npos) << error;
    MembershipConfig both = joint;
    both.next_learners = {100};  // 100 同时也在 next_voters 中
    both = NormalizeMembershipConfig(both);
    EXPECT_FALSE(ValidateMembershipConfig(both, &error));
    EXPECT_NE(error.find("disjoint"), std::string::npos) << error;
  }
  // MakeJointConfig 错误用例。
  {
    MembershipConfig out;
    EXPECT_FALSE(MakeJointConfig(stable, {}, 9, 3, &out, &error));
    EXPECT_NE(error.find("empty_promote_ids"), std::string::npos) << error;
    EXPECT_FALSE(MakeJointConfig(stable, {0, 1, 2}, 9, 3, &out, &error));
    EXPECT_NE(error.find("no_learners_to_promote"), std::string::npos) << error;
    EXPECT_FALSE(MakeJointConfig(stable, {777}, 9, 3, &out, &error));
    EXPECT_NE(error.find("unknown_replica"), std::string::npos) << error;
    EXPECT_FALSE(MakeJointConfig(stable, {100, 100}, 8, 3, &out, &error));        // index 必须前进
    EXPECT_TRUE(MakeJointConfig(stable, {0, 100}, 9, 3, &out, &error)) << error;  // voter 0 被忽略
    EXPECT_EQ(out.next_voters, (std::vector<int>{0, 1, 2, 100}));
    MembershipConfig shuffled = stable;
    std::reverse(shuffled.members.begin(), shuffled.members.end());
    EXPECT_TRUE(MakeJointConfig(shuffled, {100}, 9, 3, &out, &error)) << error;  // 已规范化
  }
}

TEST(MembershipTest, CNewParentChainAndReferenceValidation) {
  const auto stable = StableThreeWithTwoLearners();
  std::string error;
  MembershipConfig joint;
  ASSERT_TRUE(MakeJointConfig(stable, {100}, 9, 3, &joint, &error)) << error;
  // C_new：精确的 parent 链，voters/learners 与 endpoint 来自 joint 新 core。
  MembershipConfig joint_all;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 9, 3, &joint_all, &error)) << error;
  EXPECT_TRUE(joint_all.next_learners.empty());
  MembershipConfig c_new;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint_all, 10, 3, &c_new, &error)) << error;
  EXPECT_FALSE(c_new.joint);
  EXPECT_TRUE(c_new.next_voters.empty());
  EXPECT_TRUE(c_new.next_learners.empty());
  EXPECT_EQ(c_new.revision, joint_all.revision + 1);
  EXPECT_EQ(c_new.index, 10);
  EXPECT_EQ(c_new.parent_revision, joint_all.revision);
  EXPECT_EQ(c_new.parent_index, joint_all.index);
  EXPECT_EQ(c_new.VoterIds(), (std::vector<int>{0, 1, 2, 100, 101}));
  EXPECT_TRUE(c_new.LearnerIds().empty());
  EXPECT_TRUE(ValidateMembershipConfig(c_new, &error)) << error;
  EXPECT_TRUE(ValidateJointNewChange(joint_all, c_new, &error)) << error;
  {
    MembershipConfig bad = c_new;
    bad.parent_index = 8;  // 未引用 joint 条目
    EXPECT_FALSE(ValidateJointNewChange(joint_all, bad, &error));
    MembershipConfig bad_rev = c_new;
    bad_rev.parent_revision = 2;
    EXPECT_FALSE(ValidateJointNewChange(joint_all, bad_rev, &error));
    MembershipConfig bad_rev2 = c_new;
    bad_rev2.revision = joint_all.revision + 2;
    EXPECT_FALSE(ValidateJointNewChange(joint_all, bad_rev2, &error));
    MembershipConfig bad_index = c_new;
    bad_index.index = joint_all.index;  // index 必须前进
    EXPECT_FALSE(ValidateJointNewChange(joint_all, bad_index, &error));
    MembershipConfig bad_term = c_new;
    bad_term.term = joint_all.term - 1;
    EXPECT_FALSE(ValidateJointNewChange(joint_all, bad_term, &error));
    MembershipConfig demoted = c_new;
    demoted.members[3].role = MemberRole::kLearner;
    EXPECT_FALSE(ValidateJointNewChange(joint_all, demoted, &error));
    MembershipConfig dropped = c_new;
    dropped.members.pop_back();
    EXPECT_FALSE(ValidateJointNewChange(joint_all, dropped, &error));
    MembershipConfig wrong_core = c_new;
    // 由 partial joint 构建的 C_new 不能补全完整的 joint。
    MembershipConfig partial;
    ASSERT_TRUE(MakeJointConfig(stable, {100}, 9, 3, &partial, &error)) << error;
    MembershipConfig partial_new;
    ASSERT_TRUE(MakeNewConfigFromJoint(partial, 10, 3, &partial_new, &error)) << error;
    wrong_core = partial_new;
    EXPECT_FALSE(ValidateJointNewChange(joint_all, wrong_core, &error));
  }
  // AdvanceMembershipConfig 使用的转换规则。
  {
    MembershipConfig out;
    EXPECT_TRUE(AdvanceMembershipConfig(stable, joint, 9, 3, &out, &error)) << error;
    MembershipConfig joint2;
    ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 9, 3, &joint2, &error)) << error;
    EXPECT_TRUE(AdvanceMembershipConfig(joint2, c_new, 10, 3, &out, &error)) << error;
    EXPECT_EQ(out.revision, c_new.revision);
    // simple -> C_new 不是仅 learner 变更
    EXPECT_FALSE(AdvanceMembershipConfig(stable, c_new, 10, 3, &out, &error));
    EXPECT_FALSE(AdvanceMembershipConfig(joint, joint2, 10, 3, &out, &error));
    EXPECT_FALSE(AdvanceMembershipConfig(joint, c_new, 10, 3, &out, &error));
    // joint parent 错误的 C_new 会被转换规则 fence。
    MembershipConfig partial;
    ASSERT_TRUE(MakeJointConfig(stable, {100}, 9, 3, &partial, &error)) << error;
    MembershipConfig partial_new;
    ASSERT_TRUE(MakeNewConfigFromJoint(partial, 10, 3, &partial_new, &error)) << error;
    EXPECT_FALSE(AdvanceMembershipConfig(partial, c_new, 10, 3, &out, &error));
    // 稳定的 simple config 不能直接跳到旧 core 已变更的 joint。
    MembershipConfig other = stable;
    other.members[0].endpoint.port += 1;
    MembershipConfig jumped;
    EXPECT_TRUE(MakeJointConfig(other, {100}, 9, 3, &jumped, &error)) << error;
    EXPECT_FALSE(ValidateJointChange(stable, jumped, &error));
    EXPECT_FALSE(AdvanceMembershipConfig(stable, jumped, 9, 3, &out, &error));
    EXPECT_FALSE(AdvanceMembershipConfig(stable, joint, 9, 4, &out, &error));  // term 不匹配
  }
}

TEST(MembershipTest, JointAndSimpleQuorumTruthTables) {
  const auto stable = StableThreeWithTwoLearners();
  std::string error;
  // simple：voters {0,1,2}；learner 100/101 从不计数。
  EXPECT_FALSE(HasVoterMajority(BootstrapConfig(), {}));
  EXPECT_FALSE(HasVoterMajority(BootstrapConfig(), {0}));
  EXPECT_FALSE(HasVoterMajority(BootstrapConfig(), {0, 100, 101}));
  EXPECT_TRUE(HasVoterMajority(BootstrapConfig(), {0, 1}));
  EXPECT_TRUE(HasVoterMajority(BootstrapConfig(), {0, 1, 100}));
  EXPECT_TRUE(HasVoterMajority(BootstrapConfig(), {0, 1, 2}));
  EXPECT_TRUE(HasVoterMajority(stable, {1, 2}));

  // joint 3 -> 5：旧 voters {0,1,2}（多数 2），新 voters {0,1,2,100,101}（多数 3）。
  MembershipConfig joint_3_5;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 9, 3, &joint_3_5, &error)) << error;
  EXPECT_FALSE(HasVoterMajority(joint_3_5, {}));
  EXPECT_FALSE(HasVoterMajority(joint_3_5, {0, 1}));         // 仅旧侧多数派
  EXPECT_FALSE(HasVoterMajority(joint_3_5, {0, 100, 101}));  // 仅新侧多数派
  EXPECT_TRUE(HasVoterMajority(joint_3_5, {0, 1, 100}));     // 旧 2/3 且新 3/5
  EXPECT_TRUE(HasVoterMajority(joint_3_5, {0, 1, 2}));       // 旧 3/3 + 新 3/5
  EXPECT_TRUE(HasVoterMajority(joint_3_5, {0, 1, 101}));     // 旧 2/3 + 新 3/5
  EXPECT_TRUE(HasVoterMajority(joint_3_5, {1, 2, 100}));     // 旧 2/3 + 新 3/5
  EXPECT_TRUE(HasVoterMajority(joint_3_5, {0, 1, 2, 100}));  // 旧 3/3，新 4/5
  EXPECT_TRUE(HasVoterMajority(joint_3_5, {0, 1, 2, 100, 101}));

  // joint 3 -> 4：旧 {0,1,2}（多数 2），新 {0,1,2,100}（多数 3）。
  MembershipConfig joint_3_4;
  ASSERT_TRUE(MakeJointConfig(stable, {100}, 9, 3, &joint_3_4, &error)) << error;
  EXPECT_FALSE(HasVoterMajority(joint_3_4, {0, 1}));      // 旧 2/3，新 2/4 -> 新侧票数不足
  EXPECT_FALSE(HasVoterMajority(joint_3_4, {0, 100}));    // 旧 1/3 -> 旧侧票数不足
  EXPECT_FALSE(HasVoterMajority(joint_3_4, {100, 101}));  // 旧 0/3
  EXPECT_TRUE(HasVoterMajority(joint_3_4, {0, 1, 100}));  // 旧 2/3，新 3/4
  EXPECT_TRUE(HasVoterMajority(joint_3_4, {0, 2, 100}));
  EXPECT_FALSE(HasVoterMajority(joint_3_4, {0, 1, 101}));  // 旧 2/3，新 2/4
  EXPECT_TRUE(HasVoterMajority(joint_3_4, {0, 1, 2}));

  // MajorityIndexForVoters / QuorumCandidateIndex。
  // simple：voters 0,1,2；self 0 的 last 为 10；匹配 1=8、2=6 -> 排序 [10,8,6] -> 8。
  const std::vector<int> match_simple{0, 8, 6};
  EXPECT_EQ(MajorityIndexForVoters({0, 1, 2}, 0, 10, match_simple), 8);
  // 不在 voter 集内的节点从不把自身计入。
  EXPECT_EQ(MajorityIndexForVoters({1, 2}, 0, 100, match_simple), 6);
  EXPECT_EQ(MajorityIndexForVoters({}, 0, 100, match_simple), 0);
  EXPECT_EQ(QuorumCandidateIndex(BootstrapConfig(), 0, 10, match_simple), 8);
  MembershipConfig voters_1_2 = BootstrapConfig();
  voters_1_2.members = {MembershipMember{1, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7001}},
                        MembershipMember{2, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7002}}};
  EXPECT_TRUE(ValidateMembershipConfig(voters_1_2, &error)) << error;
  EXPECT_EQ(QuorumCandidateIndex(voters_1_2, 0, 100, match_simple), 6);

  // joint 3 -> 5 的 candidate = min(旧多数派 index, 新多数派 index)。
  std::vector<int> match_joint(102, 0);
  match_joint[0] = 20;  // 被忽略（使用 self 的 last index）
  match_joint[1] = 20;
  match_joint[2] = 3;
  match_joint[100] = 2;
  match_joint[101] = 1;
  // 旧：[20(self),20,3] -> 20；新：[20,20,3,2,1] -> 3；candidate = min = 3
  EXPECT_EQ(MajorityIndexForVoters(joint_3_5.OldVoterIds(), 0, 20, match_joint), 20);
  EXPECT_EQ(MajorityIndexForVoters(joint_3_5.NewVoterIds(), 0, 20, match_joint), 3);
  EXPECT_EQ(QuorumCandidateIndex(joint_3_5, 0, 20, match_joint), 3);
  // 只有两个被 promote 的 learner 都达到 20 后，新侧多数派才达到 20。
  match_joint[100] = 20;
  EXPECT_EQ(MajorityIndexForVoters(joint_3_5.NewVoterIds(), 0, 20, match_joint), 20);
  EXPECT_EQ(QuorumCandidateIndex(joint_3_5, 0, 20, match_joint), 20);
  match_joint[100] = 2;
  match_joint[101] = 20;
  // 新侧排序 [20,20,20,3,2] -> 20；旧侧 20 -> candidate 20
  EXPECT_EQ(QuorumCandidateIndex(joint_3_5, 0, 20, match_joint), 20);
}

TEST(MembershipTest, RemoveConfigBuilderRules) {
  const auto stable = StableThreeWithTwoLearners();  // voters {0,1,2}，learners {100,101}，rev3/index8/term2
  std::string error;
  // 仅移除 learner：simple config，voter 集不变，parent 链 +1。
  MembershipConfig next;
  ASSERT_TRUE(MakeRemoveConfig(stable, {100}, 9, 3, &next, &error)) << error;
  EXPECT_FALSE(next.joint);
  EXPECT_EQ(next.revision, 4);
  EXPECT_EQ(next.parent_revision, stable.revision);
  EXPECT_EQ(next.parent_index, stable.index);
  EXPECT_EQ(next.VoterIds(), (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(next.LearnerIds(), (std::vector<int>{101}));
  EXPECT_TRUE(ValidateMembershipConfig(next, &error)) << error;
  EXPECT_TRUE(ValidateLearnerOnlyChange(stable, next, &error)) << error;
  MembershipConfig decoded;
  ASSERT_TRUE(DecodeMembershipConfig(EncodeMembershipConfig(next), &decoded, &error)) << error;
  EXPECT_FALSE(decoded.joint);
  EXPECT_FALSE(decoded.IsMember(100));

  // 移除 voter：一个 joint；被移除的 voter 不保留为 learner，endpoint 沿用旧 core。
  ASSERT_TRUE(MakeRemoveConfig(stable, {1}, 9, 3, &next, &error)) << error;
  EXPECT_TRUE(next.joint);
  EXPECT_EQ(next.revision, 4);
  EXPECT_EQ(next.OldVoterIds(), (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(next.next_voters, (std::vector<int>{0, 2}));
  EXPECT_EQ(next.next_learners, (std::vector<int>{100, 101}));
  EXPECT_FALSE(next.IsLearner(1));
  // joint 阶段旧 voter 1 仍计入旧侧，但它
  // 既不是新 voter，也不保留为 learner。
  EXPECT_TRUE(next.IsVoter(1));
  const auto new_voters = next.NewVoterIds();
  EXPECT_EQ(std::find(new_voters.begin(), new_voters.end(), 1), new_voters.end());
  EXPECT_EQ(std::find(next.next_learners.begin(), next.next_learners.end(), 1), next.next_learners.end());
  EXPECT_TRUE(ValidateMembershipConfig(next, &error)) << error;
  EXPECT_TRUE(ValidateJointChange(stable, next, &error)) << error;
  ASSERT_TRUE(DecodeMembershipConfig(EncodeMembershipConfig(next), &decoded, &error)) << error;
  EXPECT_TRUE(decoded.joint);
  EXPECT_EQ(decoded.next_voters, next.next_voters);
  EXPECT_EQ(decoded.next_learners, next.next_learners);
  MembershipConfig c_new;
  ASSERT_TRUE(MakeNewConfigFromJoint(next, 10, 3, &c_new, &error)) << error;
  EXPECT_FALSE(c_new.joint);
  EXPECT_EQ(c_new.VoterIds(), (std::vector<int>{0, 2}));
  EXPECT_EQ(c_new.LearnerIds(), (std::vector<int>{100, 101}));
  EXPECT_FALSE(c_new.IsMember(1));
  EXPECT_TRUE(ValidateMembershipConfig(c_new, &error)) << error;
  EXPECT_TRUE(ValidateJointNewChange(next, c_new, &error)) << error;

  // 批量移除 voters + learners 是单个 joint revision。
  ASSERT_TRUE(MakeRemoveConfig(stable, {1, 101}, 9, 3, &next, &error)) << error;
  EXPECT_TRUE(next.joint);
  EXPECT_EQ(next.revision, 4);
  EXPECT_EQ(next.next_voters, (std::vector<int>{0, 2}));
  EXPECT_EQ(next.next_learners, (std::vector<int>{100}));
  // 批量仅移除 learner 是一个 simple config。
  ASSERT_TRUE(MakeRemoveConfig(stable, {100, 101}, 9, 3, &next, &error)) << error;
  EXPECT_FALSE(next.joint);
  EXPECT_TRUE(next.LearnerIds().empty());
  EXPECT_EQ(next.revision, 4);

  // 错误规则：空 / 非法 / 未知目标，且绝不移除最后一个 voter。
  MembershipConfig out;
  EXPECT_FALSE(MakeRemoveConfig(stable, {}, 9, 3, &out, &error));
  EXPECT_NE(error.find("empty_remove_ids"), std::string::npos) << error;
  EXPECT_FALSE(MakeRemoveConfig(stable, {-1}, 9, 3, &out, &error));
  EXPECT_NE(error.find("invalid_remove_target"), std::string::npos) << error;
  EXPECT_FALSE(MakeRemoveConfig(stable, {999}, 9, 3, &out, &error));
  EXPECT_NE(error.find("unknown_replica"), std::string::npos) << error;
  EXPECT_FALSE(MakeRemoveConfig(stable, {0, 1, 2}, 9, 3, &out, &error));
  EXPECT_NE(error.find("last_voter"), std::string::npos) << error;
  EXPECT_FALSE(MakeRemoveConfig(stable, {0, 1, 2, 100}, 9, 3, &out, &error));
  EXPECT_NE(error.find("last_voter"), std::string::npos) << error;
}

TEST(MembershipTest, ReplaceConfigBuilderRules) {
  const auto stable = StableThreeWithTwoLearners();  // voters {0,1,2}，learners {100,101}
  std::string error;
  MembershipConfig repl;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0}, {100}, 9, 3, &repl, &error)) << error;
  EXPECT_TRUE(repl.joint);
  EXPECT_EQ(repl.revision, 4);
  EXPECT_EQ(repl.parent_revision, stable.revision);
  EXPECT_EQ(repl.parent_index, stable.index);
  EXPECT_EQ(repl.OldVoterIds(), (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(repl.next_voters, (std::vector<int>{1, 2, 100}));
  EXPECT_EQ(repl.next_learners, (std::vector<int>{101}));
  EXPECT_TRUE(ValidateMembershipConfig(repl, &error)) << error;
  EXPECT_TRUE(ValidateJointChange(stable, repl, &error)) << error;
  MembershipConfig decoded;
  ASSERT_TRUE(DecodeMembershipConfig(EncodeMembershipConfig(repl), &decoded, &error)) << error;
  EXPECT_TRUE(decoded.joint);
  EXPECT_EQ(decoded.next_voters, repl.next_voters);
  EXPECT_EQ(decoded.next_learners, repl.next_learners);

  // C_new 完成替换：旧 voter 0 消失，100 成为 voter，101 保持 learner。
  MembershipConfig c_new;
  ASSERT_TRUE(MakeNewConfigFromJoint(repl, 10, 3, &c_new, &error)) << error;
  EXPECT_FALSE(c_new.joint);
  EXPECT_EQ(c_new.VoterIds(), (std::vector<int>{1, 2, 100}));
  EXPECT_EQ(c_new.LearnerIds(), (std::vector<int>{101}));
  EXPECT_FALSE(c_new.IsMember(0));
  EXPECT_TRUE(ValidateMembershipConfig(c_new, &error)) << error;
  EXPECT_TRUE(ValidateJointNewChange(repl, c_new, &error)) << error;
  EXPECT_EQ(EncodeMembershipConfig(NormalizeMembershipConfig(c_new)), EncodeMembershipConfig(c_new));

  // 批量 replace 是单个 joint revision。
  MembershipConfig batch;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0, 1}, {100, 101}, 9, 3, &batch, &error)) << error;
  EXPECT_TRUE(batch.joint);
  EXPECT_EQ(batch.revision, 4);
  EXPECT_EQ(batch.next_voters, (std::vector<int>{2, 100, 101}));
  EXPECT_TRUE(batch.next_learners.empty());
  MembershipConfig batch_new;
  ASSERT_TRUE(MakeNewConfigFromJoint(batch, 10, 3, &batch_new, &error)) << error;
  EXPECT_EQ(batch_new.VoterIds(), (std::vector<int>{2, 100, 101}));
  EXPECT_TRUE(batch_new.LearnerIds().empty());

  // 非法 replace 请求：old 必须是 voter，new 必须是 learner，唯一且互不相同。
  MembershipConfig out;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {0}, {1}, 9, 3, &out, &error));
  EXPECT_NE(error.find("new_already_voter"), std::string::npos) << error;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {100}, {101}, 9, 3, &out, &error));
  EXPECT_NE(error.find("old_not_voter"), std::string::npos) << error;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {0}, {999}, 9, 3, &out, &error));
  EXPECT_NE(error.find("unknown_replica"), std::string::npos) << error;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {0}, {0}, 9, 3, &out, &error));
  EXPECT_NE(error.find("invalid_replace_target"), std::string::npos) << error;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {0, 1}, {100}, 9, 3, &out, &error));
  EXPECT_NE(error.find("invalid_replace_pairs"), std::string::npos) << error;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {0, 0}, {100, 101}, 9, 3, &out, &error));
  EXPECT_NE(error.find("duplicate_replace_source"), std::string::npos) << error;
  EXPECT_FALSE(MakeReplaceJointConfig(stable, {0, 1}, {100, 100}, 9, 3, &out, &error));
  EXPECT_NE(error.find("duplicate_replace_target"), std::string::npos) << error;

  // 新 voter 必须来自旧 learners（不在 members 中的 id 会被拒绝）。
  MembershipConfig bad = repl;
  bad.next_voters = {1, 2, 100, 999};
  bad = NormalizeMembershipConfig(bad);
  EXPECT_FALSE(ValidateMembershipConfig(bad, &error));
  // 旧 voter 0 不能降级为 learner。
  bad = repl;
  bad.next_voters = {1, 2};
  bad.next_learners = {0, 101};
  bad = NormalizeMembershipConfig(bad);
  EXPECT_FALSE(ValidateMembershipConfig(bad, &error));
  EXPECT_NE(error.find("demote"), std::string::npos) << error;

  // 保留的 endpoint 在 joint 和 C_new 中都不可变。
  bad = repl;
  bad.members[0].endpoint.port += 1;
  EXPECT_FALSE(ValidateJointChange(stable, bad, &error));
  bad = c_new;
  bad.members[0].endpoint.port += 1;
  EXPECT_FALSE(ValidateJointNewChange(repl, bad, &error));
  EXPECT_NE(error.find("endpoint"), std::string::npos) << error;
  // C_new 必须恰好包含 joint 新 core（不能含被移除的旧 id，也不能缺新 voter）。
  bad = c_new;
  bad.members.push_back(MembershipMember{0, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7000}});
  bad = NormalizeMembershipConfig(bad);
  EXPECT_FALSE(ValidateJointNewChange(repl, bad, &error));
  bad = c_new;
  bad.members.erase(bad.members.begin() + 2);  // 移除 voter 100
  EXPECT_FALSE(ValidateJointNewChange(repl, bad, &error));
  // C_new parent 链 / 引用校验保持 FENCE。
  bad = c_new;
  bad.parent_index = repl.index - 1;
  EXPECT_FALSE(ValidateJointNewChange(repl, bad, &error));
  bad = c_new;
  bad.revision = repl.revision + 2;
  EXPECT_FALSE(ValidateJointNewChange(repl, bad, &error));
  EXPECT_FALSE(AdvanceMembershipConfig(stable, c_new, 10, 3, &out, &error));
}

TEST(MembershipTest, RemoveReplaceJointQuorumTruthTables) {
  std::string error;
  // 5 voters {0..4} + learner 100；移除 voters {3,4} -> 新 voters {0,1,2}。
  MembershipConfig five;
  five.revision = 1;
  for (int id = 0; id < 5; id++) {
    five.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7300 + id}});
  }
  five.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 7400}});
  five = NormalizeMembershipConfig(five);
  MembershipConfig remove;
  ASSERT_TRUE(MakeRemoveConfig(five, {3, 4}, 2, 1, &remove, &error)) << error;
  EXPECT_TRUE(remove.joint);
  EXPECT_EQ(remove.OldVoterIds(), (std::vector<int>{0, 1, 2, 3, 4}));
  EXPECT_EQ(remove.next_voters, (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(remove.next_learners, (std::vector<int>{100}));
  // 旧侧多数：5 个中 3 个；新侧多数：3 个中 2 个。两侧都必须满足。
  EXPECT_FALSE(HasVoterMajority(remove, {0, 1}));       // 旧侧 2/5，不足
  EXPECT_FALSE(HasVoterMajority(remove, {0, 3, 4}));    // 旧侧 3/5 满足，新侧 1/3 不足
  EXPECT_FALSE(HasVoterMajority(remove, {0, 1, 100}));  // 旧侧 2/5 不足，新侧 2/3 满足；learner 从不计数
  EXPECT_TRUE(HasVoterMajority(remove, {0, 1, 2}));     // 旧 3/5 且新 3/3
  EXPECT_TRUE(HasVoterMajority(remove, {0, 1, 3}));     // 旧 3/5 且新 2/3
  EXPECT_TRUE(HasVoterMajority(remove, {0, 1, 3, 4}));  // 旧 4/5 且新 2/3
  std::vector<int> match(101, 0);
  match[0] = 20;
  match[1] = 18;
  match[2] = 16;
  match[3] = 14;
  match[4] = 12;
  match[100] = 10;
  EXPECT_EQ(MajorityIndexForVoters(remove.OldVoterIds(), 0, 20, match), 16);  // 排序 20,18,16,14,12 -> idx2
  EXPECT_EQ(MajorityIndexForVoters(remove.NewVoterIds(), 0, 20, match), 18);  // 排序 20,18,16 -> idx1
  EXPECT_EQ(QuorumCandidateIndex(remove, 0, 20, match), 16);

  // 3 -> 3 replace：旧 {0,1,2}，learner 100 替换 voter 1 -> 新 {0,2,100}。
  MembershipConfig three;
  three.revision = 1;
  for (int id = 0; id < 3; id++) {
    three.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 7500 + id}});
  }
  three.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 7600}});
  three = NormalizeMembershipConfig(three);
  MembershipConfig repl;
  ASSERT_TRUE(MakeReplaceJointConfig(three, {1}, {100}, 2, 1, &repl, &error)) << error;
  EXPECT_FALSE(HasVoterMajority(repl, {0}));         // 旧 1/3，新 1/3
  EXPECT_FALSE(HasVoterMajority(repl, {0, 1}));      // 旧 2/3 满足，新 {0}=1/3 不足
  EXPECT_FALSE(HasVoterMajority(repl, {0, 100}));    // 旧 {0}=1/3 不足，新 2/3 满足
  EXPECT_FALSE(HasVoterMajority(repl, {1, 2}));      // 旧 2/3 满足，新 {2}=1/3 不足
  EXPECT_TRUE(HasVoterMajority(repl, {0, 2}));       // 旧 {0,2}=2/3 且新 {0,2}=2/3
  EXPECT_TRUE(HasVoterMajority(repl, {1, 2, 100}));  // 旧 {1,2}=2/3 且新 {2,100}=2/3
  std::vector<int> match3(101, 0);
  match3[0] = 15;
  match3[1] = 14;
  match3[2] = 13;
  match3[100] = 12;
  EXPECT_EQ(QuorumCandidateIndex(repl, 0, 15, match3), 13);
}

}  // namespace bustub::replication

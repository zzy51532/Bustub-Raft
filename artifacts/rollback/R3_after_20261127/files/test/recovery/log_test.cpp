//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_test.cpp
//
// Identification: test/recovery/log_test.cpp
//
// U10 回归：日志级别过滤、SetSink 捕获、JSON 字段/转义。
// 默认（未 Configure）只输出 warn+，避免测试/嵌入方被 info 刷屏。
//
//===----------------------------------------------------------------------===//

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/log.h"

namespace bustub::replication {

namespace {

class LogSink {
 public:
  LogSink() {
    Logger::SetSink([this](const std::string &line) { lines_.push_back(line); });
  }
  ~LogSink() { Logger::SetSink({}); }
  auto Lines() const -> const std::vector<std::string> & { return lines_; }

 private:
  std::vector<std::string> lines_;
};

}  // namespace

TEST(LogTest, LevelFilterAndTextFields) {
  LogSink sink;
  Logger::Configure(false, 7, LogLevel::kWarn);

  Logger::Event(LogLevel::kInfo, "should_be_filtered", {{"index", "1"}});
  Logger::Event(LogLevel::kWarn, "election_abort", {{"reason", "no_quorum"}, {"votes", "1"}});
  Logger::Event(LogLevel::kError, "persist_fail", {{"op", "append_entries"}});

  ASSERT_EQ(sink.Lines().size(), 2U);
  EXPECT_NE(sink.Lines()[0].find("event=election_abort"), std::string::npos) << sink.Lines()[0];
  EXPECT_NE(sink.Lines()[0].find("warn node=7"), std::string::npos) << sink.Lines()[0];
  EXPECT_NE(sink.Lines()[0].find("reason=no_quorum"), std::string::npos);
  EXPECT_NE(sink.Lines()[1].find("error node=7"), std::string::npos) << sink.Lines()[1];
}

TEST(LogTest, JsonFieldTypesAndEscaping) {
  LogSink sink;
  Logger::Configure(true, 3, LogLevel::kDebug);

  Logger::Event(LogLevel::kInfo, "snap\"shot", {{"index", "42"}, {"note", "a\nb"}});
  Logger::Event(LogLevel::kDebug, "debug_only", {});

  ASSERT_EQ(sink.Lines().size(), 2U);
  const auto &json = sink.Lines()[0];
  EXPECT_NE(json.find("\"level\":\"info\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"node\":3"), std::string::npos) << json;
  EXPECT_NE(json.find("\"index\":42"), std::string::npos) << "纯数字字段不应加引号: " << json;
  EXPECT_NE(json.find("\"note\":\"a\\nb\""), std::string::npos) << "换行应被转义: " << json;
  EXPECT_NE(json.find("snap\\\"shot"), std::string::npos) << "event 名里的引号应被转义: " << json;
  EXPECT_NE(sink.Lines()[1].find("\"level\":\"debug\""), std::string::npos);

  // 恢复默认，避免影响其它测试（同一进程内）。
  Logger::Configure(false, 0, LogLevel::kWarn);
}

TEST(LogTest, ParseLevelAndMinLevel) {
  LogLevel level = LogLevel::kInfo;
  ASSERT_TRUE(Logger::ParseLevel("debug", &level));
  EXPECT_EQ(level, LogLevel::kDebug);
  ASSERT_TRUE(Logger::ParseLevel("info", &level));
  EXPECT_EQ(level, LogLevel::kInfo);
  ASSERT_TRUE(Logger::ParseLevel("warn", &level));
  EXPECT_EQ(level, LogLevel::kWarn);
  ASSERT_TRUE(Logger::ParseLevel("warning", &level));
  EXPECT_EQ(level, LogLevel::kWarn);
  ASSERT_TRUE(Logger::ParseLevel("error", &level));
  EXPECT_EQ(level, LogLevel::kError);
  EXPECT_FALSE(Logger::ParseLevel("verbose", &level));
  EXPECT_EQ(level, LogLevel::kError) << "非法值不应改写输出";

  LogSink sink;
  Logger::Configure(false, 0, LogLevel::kError);
  EXPECT_EQ(Logger::MinLevel(), LogLevel::kError);
  Logger::Event(LogLevel::kWarn, "filtered", {});
  Logger::Event(LogLevel::kError, "kept", {});
  ASSERT_EQ(sink.Lines().size(), 1U);
  EXPECT_NE(sink.Lines()[0].find("error node=0 event=kept"), std::string::npos);

  Logger::Configure(false, 0, LogLevel::kWarn);
}

}  // namespace bustub::replication

#include "summary_cache.h"
#include "redis_client.h"
#include <gtest/gtest.h>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
    std::string test_redis_host()
    {
        const char *value = std::getenv("P2_REDIS_HOST");
        return value != nullptr ? value : "127.0.0.1";
    }

    int test_redis_port()
    {
        const char *value = std::getenv("P2_REDIS_PORT");
        return value != nullptr ? std::stoi(value) : 16379;
    }

    class SummaryCacheTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            control_ = std::make_unique<RedisClient>(test_redis_host(), test_redis_port(), timeval{1, 0});
            client_ = std::make_unique<RedisClient>(test_redis_host(), test_redis_port(), timeval{1, 0});
            ASSERT_TRUE(control_->ready()) << "Redis 控制连接失败：" << control_->error_message();
            ASSERT_TRUE(client_->ready()) << "Redis 缓存连接失败：" << client_->error_message();
            cache_ = std::make_unique<SummaryCache>(*client_);
            static std::uint64_t sequence = 0;
            player_id_ = 8'800'000'000'000'000'000ULL + static_cast<std::uint64_t>(::getpid()) * 10000 + (++sequence) * 4;
            other_player_id_ = player_id_ + 1;
            key_ = summary_key(player_id_);
            other_key_ = summary_key(other_player_id_);
            for (const std::string &key : {key_, other_key_})
            {
                long long exists = -1;
                ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key}, exists));
                ASSERT_EQ(exists, 0) << "测试键已存在，停止以保留原数据：" << key;
                owned_keys_.push_back(key);
            }
        }

        void TearDown() override
        {
            if (!control_ || !control_->ready())
            {
                return;
            }
            for (const std::string &key : owned_keys_)
            {
                RedisCommandResult result = control_->command({"DEL", key});
                EXPECT_EQ(result.states, RedisCommandStates::Ok) << "清理测试键失败：" << key << "，" << result.message;
                EXPECT_TRUE(result.reply) << "清理测试键时没有收到回复：" << key;
                if (result.reply)
                {
                    EXPECT_EQ(result.reply->type, REDIS_REPLY_INTEGER) << "清理测试键时 DEL 回复类型错误";
                }
            }
        }

        std::string summary_key(std::uint64_t player_id) const
        {
            return "p2:summary:" + std::to_string(player_id);
        }

        PlayerSummary sample(std::uint64_t player_id) const
        {
            return {player_id, "2026-10-21 12:34:56", std::string("match-001")};
        }

        void expect_state(const SummaryCacheResult &result, SummaryCacheStates expected)
        {
            ASSERT_EQ(result.states, expected) << "摘要缓存状态错误：" << result.message;
        }

        void expect_summary(const SummaryCacheResult &result, const PlayerSummary &expected)
        {
            ASSERT_NO_FATAL_FAILURE(expect_state(result, SummaryCacheStates::Success));
            ASSERT_TRUE(result.summary) << "缓存命中成功但未返回摘要";
            EXPECT_EQ(result.summary->player_id, expected.player_id) << "玩家 ID 不一致";
            EXPECT_EQ(result.summary->created_at, expected.created_at) << "创建时间未完整还原";
            EXPECT_EQ(result.summary->active_match_id, expected.active_match_id) << "比赛 ID 或 optional 有值状态不一致";
        }

        void read_integer(const std::vector<std::string> &arguments, long long &value)
        {
            RedisCommandResult result = control_->command(arguments);
            ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
            ASSERT_TRUE(result.reply) << "Redis 没有返回回复";
            ASSERT_EQ(result.reply->type, REDIS_REPLY_INTEGER) << "Redis 命令应返回整数";
            value = result.reply->integer;
        }

        void read_value(const std::string &key, std::string &value)
        {
            RedisCommandResult result = control_->command({"GET", key});
            ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
            ASSERT_TRUE(result.reply);
            ASSERT_EQ(result.reply->type, REDIS_REPLY_STRING);
            ASSERT_NE(result.reply->str, nullptr);
            value.assign(result.reply->str, result.reply->len);
        }

        void write_raw(const std::string &key, const std::string &value)
        {
            RedisCommandResult result = control_->command({"SET", key, value, "PX", "60000"});
            ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
            ASSERT_TRUE(result.reply);
            ASSERT_EQ(result.reply->type, REDIS_REPLY_STATUS);
            ASSERT_NE(result.reply->str, nullptr);
            ASSERT_EQ(std::string(result.reply->str, result.reply->len), "OK");
        }

        std::unique_ptr<RedisClient> control_;
        std::unique_ptr<RedisClient> client_;
        std::unique_ptr<SummaryCache> cache_;
        std::uint64_t player_id_{0};
        std::uint64_t other_player_id_{0};
        std::string key_;
        std::string other_key_;
        std::vector<std::string> owned_keys_;
    };

    TEST_F(SummaryCacheTest, MissingKeyReturnsMiss)
    {
        const SummaryCacheResult result = cache_->get_summary(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(result, SummaryCacheStates::Miss));
        EXPECT_FALSE(result.summary) << "未命中不能返回伪造摘要";
    }

    TEST_F(SummaryCacheTest, PutGetAndExpirationArePresentTogether)
    {
        const PlayerSummary original = sample(player_id_);
        const SummaryCacheResult written = cache_->put_summary(original, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_state(written, SummaryCacheStates::Success));
        EXPECT_FALSE(written.summary) << "写入结果无需携带查询摘要";
        ASSERT_NO_FATAL_FAILURE(expect_summary(cache_->get_summary(player_id_), original));
        long long ttl = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PTTL", key_}, ttl));
        EXPECT_GT(ttl, 0) << "写入成功后必须具有有效期";
        EXPECT_LE(ttl, 60000) << "TTL 单位错误或超出设定值";
    }

    TEST_F(SummaryCacheTest, OptionalAndSpecialBytesRoundTrip)
    {
        const std::vector<std::optional<std::string>> match_ids{std::nullopt, std::string(""), std::string("match \"A\"\\1"), std::string("A\0B", 3)};
        for (const std::optional<std::string> &match_id : match_ids)
        {
            PlayerSummary original{player_id_, "2026-10-21 12:34:56", match_id};
            ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(original, 60000), SummaryCacheStates::Success));
            ASSERT_NO_FATAL_FAILURE(expect_summary(cache_->get_summary(player_id_), original));
        }
    }

    TEST_F(SummaryCacheTest, InvalidArgumentsPreserveExistingValueAndDeadline)
    {
        const PlayerSummary original = sample(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(original, 60000), SummaryCacheStates::Success));
        std::string before;
        ASSERT_NO_FATAL_FAILURE(read_value(key_, before));
        long long before_deadline = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, before_deadline));
        ASSERT_GT(before_deadline, 0);
        PlayerSummary replacement = original;
        replacement.active_match_id = "should-not-be-written";
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(replacement, 0), SummaryCacheStates::InvalidArgument));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(replacement, -1), SummaryCacheStates::InvalidArgument));
        replacement.player_id = 0;
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(replacement, 60000), SummaryCacheStates::InvalidArgument));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->get_summary(0), SummaryCacheStates::InvalidArgument));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->invalidate_summary(0), SummaryCacheStates::InvalidArgument));
        std::string after;
        ASSERT_NO_FATAL_FAILURE(read_value(key_, after));
        long long after_deadline = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, after_deadline));
        EXPECT_EQ(after, before) << "非法请求修改了已有缓存";
        EXPECT_EQ(after_deadline, before_deadline) << "非法请求修改了已有有效期";
    }

    TEST_F(SummaryCacheTest, ReadsDoNotRenewExpiration)
    {
        const PlayerSummary original = sample(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(original, 60000), SummaryCacheStates::Success));
        long long before_deadline = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, before_deadline));
        ASSERT_GT(before_deadline, 0);
        for (int i = 0; i < 32; ++i)
        {
            ASSERT_NO_FATAL_FAILURE(expect_summary(cache_->get_summary(player_id_), original));
        }
        long long after_deadline = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, after_deadline));
        EXPECT_EQ(after_deadline, before_deadline) << "读取摘要不应延长 TTL";
    }

    TEST_F(SummaryCacheTest, ExpiredEntryReturnsMiss)
    {
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(sample(player_id_), 200), SummaryCacheStates::Success));
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < limit)
        {
            const SummaryCacheResult result = cache_->get_summary(player_id_);
            if (result.states == SummaryCacheStates::Miss)
            {
                EXPECT_FALSE(result.summary);
                return;
            }
            ASSERT_NO_FATAL_FAILURE(expect_state(result, SummaryCacheStates::Success));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL() << "200 毫秒 TTL 的摘要在等待窗口内没有过期";
    }

    TEST_F(SummaryCacheTest, InvalidationIsRepeatableAndDoesNotAffectOtherPlayer)
    {
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(sample(player_id_), 60000), SummaryCacheStates::Success));
        const PlayerSummary other = sample(other_player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(other, 60000), SummaryCacheStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->invalidate_summary(player_id_), SummaryCacheStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->invalidate_summary(player_id_), SummaryCacheStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->get_summary(player_id_), SummaryCacheStates::Miss));
        ASSERT_NO_FATAL_FAILURE(expect_summary(cache_->get_summary(other_player_id_), other));
    }

    TEST_F(SummaryCacheTest, InvalidationPreservesSessionKey)
    {
        const std::string session_key = "p2:session:player:" + std::to_string(player_id_);
        long long exists = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", session_key}, exists));
        ASSERT_EQ(exists, 0) << "同 ID 会话键已存在，停止以保留原数据";
        owned_keys_.push_back(session_key);
        ASSERT_NO_FATAL_FAILURE(write_raw(session_key, "session-token-must-remain"));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(sample(player_id_), 60000), SummaryCacheStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->invalidate_summary(player_id_), SummaryCacheStates::Success));
        std::string token;
        ASSERT_NO_FATAL_FAILURE(read_value(session_key, token));
        EXPECT_EQ(token, "session-token-must-remain") << "摘要失效不能删除或修改 Session";
    }

    TEST_F(SummaryCacheTest, MalformedValueDoesNotProduceSummary)
    {
        ASSERT_NO_FATAL_FAILURE(write_raw(key_, "this is not a player summary"));
        const SummaryCacheResult result = cache_->get_summary(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(result, SummaryCacheStates::InvalidData));
        EXPECT_FALSE(result.summary);
        EXPECT_FALSE(result.message.empty()) << "损坏数据应有诊断信息";
    }

    TEST_F(SummaryCacheTest, TrailingGarbageIsRejected)
    {
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(sample(player_id_), 60000), SummaryCacheStates::Success));
        std::string value;
        ASSERT_NO_FATAL_FAILURE(read_value(key_, value));
        ASSERT_NO_FATAL_FAILURE(write_raw(key_, value + " trailing-garbage"));
        const SummaryCacheResult result = cache_->get_summary(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(result, SummaryCacheStates::InvalidData));
        EXPECT_FALSE(result.summary);
    }

    TEST_F(SummaryCacheTest, DifferentPlayerPayloadIsRejected)
    {
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(sample(other_player_id_), 60000), SummaryCacheStates::Success));
        std::string other_value;
        ASSERT_NO_FATAL_FAILURE(read_value(other_key_, other_value));
        ASSERT_NO_FATAL_FAILURE(write_raw(key_, other_value));
        const SummaryCacheResult result = cache_->get_summary(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(result, SummaryCacheStates::InvalidData));
        EXPECT_FALSE(result.summary) << "不能返回其他玩家的摘要";
    }

    TEST_F(SummaryCacheTest, WrongRedisTypeReturnsStorageError)
    {
        RedisCommandResult result = control_->command({"LPUSH", key_, "unexpected-list-value"});
        ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
        ASSERT_TRUE(result.reply);
        ASSERT_EQ(result.reply->type, REDIS_REPLY_INTEGER);
        const SummaryCacheResult read = cache_->get_summary(player_id_);
        ASSERT_NO_FATAL_FAILURE(expect_state(read, SummaryCacheStates::StorageError));
        EXPECT_FALSE(read.summary);
    }

    TEST_F(SummaryCacheTest, KillingOnlyOwnedConnectionReturnsUnavailable)
    {
        RedisCommandResult id_result = client_->command({"CLIENT", "ID"});
        ASSERT_EQ(id_result.states, RedisCommandStates::Ok) << id_result.message;
        ASSERT_TRUE(id_result.reply);
        ASSERT_EQ(id_result.reply->type, REDIS_REPLY_INTEGER);
        ASSERT_GT(id_result.reply->integer, 0);
        long long killed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"CLIENT", "KILL", "ID", std::to_string(id_result.reply->integer)}, killed));
        ASSERT_EQ(killed, 1) << "应只关闭本测试拥有的缓存连接";
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->get_summary(player_id_), SummaryCacheStates::Unavailable));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->put_summary(sample(player_id_), 60000), SummaryCacheStates::Unavailable));
        ASSERT_NO_FATAL_FAILURE(expect_state(cache_->invalidate_summary(player_id_), SummaryCacheStates::Unavailable));
        RedisCommandResult ping = control_->command({"PING"});
        EXPECT_EQ(ping.states, RedisCommandStates::Ok) << "控制连接应仍然可用";
    }

    TEST_F(SummaryCacheTest, RepeatedConstructionAndDestruction)
    {
        const PlayerSummary original = sample(player_id_);
        for (int i = 0; i < 32; ++i)
        {
            RedisClient client(test_redis_host(), test_redis_port(), timeval{1, 0});
            ASSERT_TRUE(client.ready()) << "第 " << i << " 轮连接失败：" << client.error_message();
            SummaryCache cache(client);
            ASSERT_NO_FATAL_FAILURE(expect_state(cache.put_summary(original, 60000), SummaryCacheStates::Success));
            ASSERT_NO_FATAL_FAILURE(expect_summary(cache.get_summary(player_id_), original));
            ASSERT_NO_FATAL_FAILURE(expect_state(cache.invalidate_summary(player_id_), SummaryCacheStates::Success));
        }
    }
}

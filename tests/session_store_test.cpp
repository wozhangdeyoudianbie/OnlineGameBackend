#include "storage/redis/session_store.h"
#include <gtest/gtest.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <mutex>
#include <spawn.h>
#include <string>
#include <sys/time.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace
{
    ::testing::AssertionResult has_session_state(const SessionResult &result, SessionStates expected)
    {
        const auto &[states, message] = result;
        if (states == expected)
        {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << "会话状态错误：实际=" << static_cast<int>(states) << "，期望=" << static_cast<int>(expected) << "，说明=" << message;
    }

    class SessionStoreTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            ASSERT_TRUE(redis_.ready()) << "Redis 测试连接失败：" << redis_.error_message();
            static std::uint64_t sequence = 0;
            player_id_ = 9'200'000'000'000'000'000ULL + static_cast<std::uint64_t>(::getpid()) * 1000 + ++sequence;
            key_ = "p2:session:player:" + std::to_string(player_id_);
            long long exists = -1;
            ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key_}, exists));
            ASSERT_EQ(exists, 0) << "测试 key 已存在，停止测试以保留原数据：" << key_;
            owns_key_ = true;
        }

        void TearDown() override
        {
            if (!owns_key_ || !redis_.ready())
            {
                return;
            }
            long long removed = 0;
            ASSERT_NO_FATAL_FAILURE(read_integer({"DEL", key_}, removed));
            EXPECT_TRUE(removed == 0 || removed == 1) << "DEL 返回了非预期的删除数量";
        }

        void read_integer(const std::vector<std::string> &arguments, long long &value)
        {
            RedisCommandResult result = redis_.command(arguments);
            ASSERT_EQ(result.states, RedisCommandStates::Ok) << "Redis 测试命令失败：" << result.message;
            ASSERT_TRUE(result.reply) << "Redis 测试命令没有返回回复";
            ASSERT_EQ(result.reply->type, REDIS_REPLY_INTEGER) << "Redis 测试命令应返回整数";
            value = result.reply->integer;
        }

        void read_deadline(long long &deadline)
        {
            ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, deadline));
            ASSERT_GT(deadline, 0) << "测试会话必须存在并且具有到期时间";
        }

        void expect_token(const std::string &expected)
        {
            RedisCommandResult result = redis_.command({"GET", key_});
            ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
            ASSERT_TRUE(result.reply) << "GET 没有返回回复";
            ASSERT_EQ(result.reply->type, REDIS_REPLY_STRING) << "会话 key 不存在或类型错误";
            ASSERT_NE(result.reply->str, nullptr) << "GET 返回了空字符串指针";
            EXPECT_EQ(std::string(result.reply->str, result.reply->len), expected) << "Redis 中的当前 token 错误";
        }

        void expect_ttl(long long minimum_ms, long long maximum_ms)
        {
            long long ttl = 0;
            ASSERT_NO_FATAL_FAILURE(read_integer({"PTTL", key_}, ttl));
            EXPECT_GE(ttl, minimum_ms) << "TTL 过短、会话已过期或没有设置有效期";
            EXPECT_LE(ttl, maximum_ms) << "TTL 过长，请检查毫秒单位或是否错误地累加 TTL";
        }

        void expect_unchanged_session(const std::string &token, long long expected_deadline)
        {
            ASSERT_NO_FATAL_FAILURE(expect_token(token));
            long long actual_deadline = 0;
            ASSERT_NO_FATAL_FAILURE(read_deadline(actual_deadline));
            EXPECT_EQ(actual_deadline, expected_deadline) << "失败的请求改变了现有会话的到期时间";
        }

        RedisClient redis_{"127.0.0.1", 16379, timeval{1, 0}};
        SessionStore store_{redis_};
        std::uint64_t player_id_{0};
        std::string key_;
        bool owns_key_{false};
    };

    // 三组测试共用准备、清理和断言工具，同时保留原来的测试名称。
    using SessionStoreReplaceTest = SessionStoreTest;
    using SessionStoreValidateTest = SessionStoreTest;
    using SessionStoreRenewTest = SessionStoreTest;
    using SessionStoreReliabilityTest = SessionStoreTest;

    int run_session_child(const std::string &mode, std::uint64_t player_id)
    {
        RedisClient redis("127.0.0.1", 16379, timeval{1, 0});
        if (!redis.ready())
        {
            std::cerr << "子进程 Redis 连接失败：" << redis.error_message() << '\n';
            return 10;
        }
        SessionStore store(redis);
        if (mode == "write")
        {
            const SessionResult result = store.replace_session(player_id, "token-from-process", 300000);
            const auto &[states, message] = result;
            if (states != SessionStates::Success)
            {
                std::cerr << "子进程写入会话失败：" << message << '\n';
                return 11;
            }
            return 0;
        }
        if (mode == "renew")
        {
            const SessionResult validation = store.validate_session(player_id, "token-from-process");
            const auto &[validation_states, validation_message] = validation;
            if (validation_states != SessionStates::Success)
            {
                std::cerr << "新进程验证已有会话失败：" << validation_message << '\n';
                return 12;
            }
            const SessionResult renewal = store.renew_session(player_id, "token-from-process", 120000);
            const auto &[renewal_states, renewal_message] = renewal;
            if (renewal_states != SessionStates::Success)
            {
                std::cerr << "新进程续期已有会话失败：" << renewal_message << '\n';
                return 13;
            }
            return 0;
        }
        std::cerr << "未知的会话测试子进程模式\n";
        return 2;
    }

    ::testing::AssertionResult run_fresh_process(const std::string &mode, std::uint64_t player_id)
    {
        std::string executable = "/proc/self/exe";
        std::string option = "--session-test-child";
        std::string child_mode = mode;
        std::string id = std::to_string(player_id);
        char *arguments[]{executable.data(), option.data(), child_mode.data(), id.data(), nullptr};
        pid_t child = -1;
        const int spawn_error = ::posix_spawn(&child, executable.c_str(), nullptr, nullptr, arguments, environ);
        if (spawn_error != 0)
        {
            return ::testing::AssertionFailure() << "启动会话测试子进程失败：" << std::strerror(spawn_error);
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        int status = 0;
        while (true)
        {
            const pid_t waited = ::waitpid(child, &status, WNOHANG);
            if (waited == child)
            {
                if (!WIFEXITED(status))
                {
                    return ::testing::AssertionFailure() << "会话测试子进程异常终止，等待状态=" << status;
                }
                if (WEXITSTATUS(status) != 0)
                {
                    return ::testing::AssertionFailure() << "会话测试子进程失败，退出码=" << WEXITSTATUS(status);
                }
                return ::testing::AssertionSuccess();
            }
            if (waited < 0 && errno != EINTR)
            {
                const int wait_error = errno;
                return ::testing::AssertionFailure() << "等待会话测试子进程失败：" << std::strerror(wait_error);
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                ::kill(child, SIGKILL);
                while (::waitpid(child, &status, 0) < 0 && errno == EINTR)
                {
                }
                return ::testing::AssertionFailure() << "会话测试子进程超过 10 秒未退出，已终止并回收";
            }
            // 此处仅轮询子进程退出状态，不用固定等待制造并发顺序。
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    TEST_F(SessionStoreReplaceTest, CreateSetsTokenAndTtl)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 60000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        expect_ttl(50000, 60000);
    }

    TEST_F(SessionStoreReplaceTest, ReplaceChangesTokenAndTtl)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 120000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        ASSERT_NO_FATAL_FAILURE(expect_ttl(110000, 120000));
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-B", 60000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-B"));
        expect_ttl(50000, 60000);
    }

    TEST_F(SessionStoreReplaceTest, InvalidArgumentsPreserveExistingSession)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 120000), SessionStates::Success));
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "", 60000), SessionStates::InvalidArgument));
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-B", 0), SessionStates::InvalidArgument));
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-B", -1000), SessionStates::InvalidArgument));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        expect_ttl(110000, 120000);
    }

    TEST(SessionStoreUnavailableTest, RejectsUnavailableConnection)
    {
        RedisClient redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore store(redis);
        EXPECT_TRUE(has_session_state(store.replace_session(42, "token-A", 60000), SessionStates::Unavailable));
    }

    TEST_F(SessionStoreValidateTest, AcceptsCurrentToken)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::Success));
    }

    TEST_F(SessionStoreValidateTest, RejectsDifferentToken)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-B"), SessionStates::InvalidSession));
        expect_token("token-A");
    }

    TEST_F(SessionStoreValidateTest, RejectsMissingSession)
    {
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::InvalidSession));
        long long exists = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key_}, exists));
        EXPECT_EQ(exists, 0) << "验证不存在的会话不应创建 key";
    }

    TEST_F(SessionStoreValidateTest, RejectsExpiredSession)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        // 将到期时间设为过去，确定性地构造过期状态，不依赖 sleep。
        long long changed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIREAT", key_, "1"}, changed));
        ASSERT_EQ(changed, 1) << "设置测试会话的过去到期时间失败";
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::InvalidSession));
        long long ttl = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PTTL", key_}, ttl));
        EXPECT_EQ(ttl, -2) << "过期会话应保持不存在";
    }

    TEST_F(SessionStoreValidateTest, ReplacementRejectsOldToken)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-B", 300000), SessionStates::Success));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::InvalidSession));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-B"), SessionStates::Success));
        expect_token("token-B");
    }

    TEST_F(SessionStoreValidateTest, EmptyTokenPreservesExistingSession)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, ""), SessionStates::InvalidArgument));
        expect_token("token-A");
    }

    TEST_F(SessionStoreValidateTest, ValidationPreservesTokenAndExpiration)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        long long original_deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, original_deadline));
        ASSERT_GT(original_deadline, 0) << "测试会话必须具有到期时间";
        // 调整为不同的绝对到期时间，避免同一毫秒内错误重设原 TTL 恰好未改变结果。
        const long long expected_deadline = original_deadline + 12345;
        long long changed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIREAT", key_, std::to_string(expected_deadline)}, changed));
        ASSERT_EQ(changed, 1) << "设置测试会话的到期时间失败";
        for (const std::string &token : std::vector<std::string>{"token-A", "token-B", ""})
        {
            const SessionStates expected = token.empty() ? SessionStates::InvalidArgument : token == "token-A" ? SessionStates::Success : SessionStates::InvalidSession;
            EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, token), expected));
            long long actual_deadline = 0;
            ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRETIME", key_}, actual_deadline));
            EXPECT_EQ(actual_deadline, expected_deadline) << "验证会话不应修改到期时间";
            ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        }
    }

    TEST_F(SessionStoreValidateTest, ComparesTokenUsingItsFullLength)
    {
        const std::string token("token\0A", 7);
        const std::string different_token("token\0B", 7);
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, token, 300000), SessionStates::Success));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, token), SessionStates::Success));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, different_token), SessionStates::InvalidSession));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token"), SessionStates::InvalidSession));
    }

    TEST_F(SessionStoreValidateTest, WrongRedisTypeReturnsStorageError)
    {
        // 只在本测试新建的 key 上放入错误类型，检验 RedisError 到 StorageError 的映射。
        long long length = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"LPUSH", key_, "token-A"}, length));
        ASSERT_EQ(length, 1) << "构造错误 Redis 类型失败";
        long long changed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRE", key_, "300000"}, changed));
        ASSERT_EQ(changed, 1) << "设置测试数据的清理期限失败";
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::StorageError));
        EXPECT_TRUE(redis_.ready()) << "Redis 命令错误不应使连接失效";
    }

    TEST(SessionStoreValidateUnavailableTest, RejectsUnavailableConnection)
    {
        RedisClient redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore store(redis);
        EXPECT_TRUE(has_session_state(store.validate_session(42, "token-A"), SessionStates::Unavailable));
        EXPECT_TRUE(has_session_state(store.validate_session(42, ""), SessionStates::InvalidArgument));
    }

    TEST_F(SessionStoreRenewTest, CurrentTokenSetsTtl)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 60000), SessionStates::Success));
        ASSERT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 120000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        ASSERT_NO_FATAL_FAILURE(expect_ttl(110000, 120000));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::Success));
    }

    TEST_F(SessionStoreRenewTest, RenewalCanResetToShorterTtl)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        ASSERT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 60000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        expect_ttl(50000, 60000);
    }

    TEST_F(SessionStoreRenewTest, MismatchedTokenPreservesSession)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-B", 60000), SessionStates::InvalidSession));
        expect_unchanged_session("token-A", deadline);
    }

    TEST_F(SessionStoreRenewTest, MissingSessionCannotBeCreated)
    {
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 60000), SessionStates::InvalidSession));
        long long exists = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key_}, exists));
        EXPECT_EQ(exists, 0) << "续期不存在的会话不应创建 key";
    }

    TEST_F(SessionStoreRenewTest, ExpiredSessionCannotBeRevived)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        // 主动把到期时间设为过去，构造可控过期状态，不依赖 sleep。
        long long changed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIREAT", key_, "1"}, changed));
        ASSERT_EQ(changed, 1) << "设置测试会话的过去到期时间失败";
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 60000), SessionStates::InvalidSession));
        long long ttl = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PTTL", key_}, ttl));
        EXPECT_EQ(ttl, -2) << "过期会话不应被续期请求重新创建";
    }

    TEST_F(SessionStoreRenewTest, OldTokenCannotChangeReplacementTtl)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-B", 300000), SessionStates::Success));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 60000), SessionStates::InvalidSession));
        ASSERT_NO_FATAL_FAILURE(expect_unchanged_session("token-B", deadline));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-B"), SessionStates::Success));
    }

    TEST_F(SessionStoreRenewTest, InvalidArgumentsPreserveExistingSession)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "", 60000), SessionStates::InvalidArgument));
        ASSERT_NO_FATAL_FAILURE(expect_unchanged_session("token-A", deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 0), SessionStates::InvalidArgument));
        ASSERT_NO_FATAL_FAILURE(expect_unchanged_session("token-A", deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", -1000), SessionStates::InvalidArgument));
        expect_unchanged_session("token-A", deadline);
    }

    TEST_F(SessionStoreRenewTest, ComparesTokenUsingItsFullLength)
    {
        const std::string token("token\0A", 7);
        const std::string different_token("token\0B", 7);
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, token, 300000), SessionStates::Success));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, different_token, 60000), SessionStates::InvalidSession));
        ASSERT_NO_FATAL_FAILURE(expect_unchanged_session(token, deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token", 60000), SessionStates::InvalidSession));
        ASSERT_NO_FATAL_FAILURE(expect_unchanged_session(token, deadline));
        ASSERT_TRUE(has_session_state(store_.renew_session(player_id_, token, 120000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_token(token));
        expect_ttl(110000, 120000);
    }

    TEST_F(SessionStoreRenewTest, WrongRedisTypeReturnsStorageError)
    {
        // 只操作本测试新建的 key，构造 Lua 内 GET 命令的类型错误。
        long long length = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"LPUSH", key_, "token-A"}, length));
        ASSERT_EQ(length, 1) << "构造错误 Redis 类型失败";
        long long changed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"PEXPIRE", key_, "300000"}, changed));
        ASSERT_EQ(changed, 1) << "设置测试数据的清理期限失败";
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        EXPECT_TRUE(has_session_state(store_.renew_session(player_id_, "token-A", 60000), SessionStates::StorageError));
        ASSERT_TRUE(redis_.ready()) << "Lua 命令错误不应使连接失效";
        ASSERT_NO_FATAL_FAILURE(read_integer({"LLEN", key_}, length));
        EXPECT_EQ(length, 1) << "错误类型的数据不应被续期请求覆盖";
        long long actual_deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(actual_deadline));
        EXPECT_EQ(actual_deadline, deadline) << "脚本在 GET 失败后不应修改到期时间";
    }

    TEST_F(SessionStoreRenewTest, RecreatedClientCanRenewExistingSession)
    {
        ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 300000), SessionStates::Success));
        // 仅重建客户端和 SessionStore；这项测试不声称模拟 Redis 服务或进程重启。
        {
            RedisClient recreated_redis("127.0.0.1", 16379, timeval{1, 0});
            ASSERT_TRUE(recreated_redis.ready()) << "重新建立 Redis 连接失败：" << recreated_redis.error_message();
            SessionStore recreated_store(recreated_redis);
            ASSERT_TRUE(has_session_state(recreated_store.validate_session(player_id_, "token-A"), SessionStates::Success));
            ASSERT_TRUE(has_session_state(recreated_store.renew_session(player_id_, "token-A", 120000), SessionStates::Success));
        }
        ASSERT_NO_FATAL_FAILURE(expect_token("token-A"));
        ASSERT_NO_FATAL_FAILURE(expect_ttl(110000, 120000));
        EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::Success));
    }

    TEST(SessionStoreRenewUnavailableTest, RejectsUnavailableConnection)
    {
        RedisClient redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore store(redis);
        EXPECT_TRUE(has_session_state(store.renew_session(42, "token-A", 60000), SessionStates::Unavailable));
        EXPECT_TRUE(has_session_state(store.renew_session(42, "", 60000), SessionStates::InvalidArgument));
        EXPECT_TRUE(has_session_state(store.renew_session(42, "token-A", 0), SessionStates::InvalidArgument));
        EXPECT_TRUE(has_session_state(store.renew_session(42, "token-A", -1000), SessionStates::InvalidArgument));
    }

    TEST_F(SessionStoreReliabilityTest, ConcurrentRenewAndReplaceKeepNewSession)
    {
        RedisClient renewal_redis("127.0.0.1", 16379, timeval{1, 0});
        RedisClient replacement_redis("127.0.0.1", 16379, timeval{1, 0});
        ASSERT_TRUE(renewal_redis.ready()) << renewal_redis.error_message();
        ASSERT_TRUE(replacement_redis.ready()) << replacement_redis.error_message();
        SessionStore renewal_store(renewal_redis);
        SessionStore replacement_store(replacement_redis);
        for (int round = 0; round < 100; ++round)
        {
            SCOPED_TRACE("第 " + std::to_string(round) + " 轮续期与替换竞争");
            ASSERT_TRUE(has_session_state(store_.replace_session(player_id_, "token-A", 120000), SessionStates::Success));
            SessionResult renewal_result{SessionStates::StorageError, "续期线程尚未执行"};
            SessionResult replacement_result{SessionStates::StorageError, "替换线程尚未执行"};
            std::mutex mutex;
            std::condition_variable condition;
            int arrived = 0;
            bool started = false;
            const auto wait_for_start = [&]()
            {
                std::unique_lock<std::mutex> lock(mutex);
                ++arrived;
                condition.notify_all();
                condition.wait(lock, [&]() { return started; });
            };
            std::thread renewal_thread;
            std::thread replacement_thread;
            try
            {
                renewal_thread = std::thread([&]()
                {
                    wait_for_start();
                    renewal_result = renewal_store.renew_session(player_id_, "token-A", 300000);
                });
                replacement_thread = std::thread([&]()
                {
                    wait_for_start();
                    replacement_result = replacement_store.replace_session(player_id_, "token-B", 60000);
                });
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    condition.wait(lock, [&]() { return arrived == 2; });
                    started = true;
                }
                condition.notify_all();
            }
            catch (...)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    started = true;
                }
                condition.notify_all();
                if (renewal_thread.joinable())
                {
                    renewal_thread.join();
                }
                if (replacement_thread.joinable())
                {
                    replacement_thread.join();
                }
                throw;
            }
            renewal_thread.join();
            replacement_thread.join();
            ASSERT_TRUE(has_session_state(replacement_result, SessionStates::Success));
            const auto &[renewal_states, renewal_message] = renewal_result;
            EXPECT_TRUE(renewal_states == SessionStates::Success || renewal_states == SessionStates::InvalidSession) << "续期返回了非预期状态：" << renewal_message;
            ASSERT_NO_FATAL_FAILURE(expect_token("token-B"));
            ASSERT_NO_FATAL_FAILURE(expect_ttl(50000, 60000));
            EXPECT_TRUE(has_session_state(store_.validate_session(player_id_, "token-A"), SessionStates::InvalidSession));
        }
    }

    TEST_F(SessionStoreReliabilityTest, SessionSurvivesWriterProcessExit)
    {
        ASSERT_TRUE(run_fresh_process("write", player_id_));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-from-process"));
        ASSERT_NO_FATAL_FAILURE(expect_ttl(290000, 300000));
        ASSERT_TRUE(run_fresh_process("renew", player_id_));
        ASSERT_NO_FATAL_FAILURE(expect_token("token-from-process"));
        expect_ttl(110000, 120000);
    }
}

int main(int argc, char **argv)
{
    if (argc == 4 && std::string(argv[1]) == "--session-test-child")
    {
        try
        {
            return run_session_child(argv[2], std::stoull(argv[3]));
        }
        catch (const std::exception &error)
        {
            std::cerr << "会话测试子进程发生异常：" << error.what() << '\n';
            return 2;
        }
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

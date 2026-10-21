#include "player_data/session_service.h"
#include "storage/mysql/mysql_RAII.h"
#include <gtest/gtest.h>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace
{
    ::testing::AssertionResult has_open_state(const OpenSessionResult &result, OpenSessionStates expected)
    {
        if (result.states == expected)
        {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << "创建会话状态错误：实际=" << static_cast<int>(result.states) << "，期望=" << static_cast<int>(expected) << "，说明=" << result.message;
    }

    ::testing::AssertionResult has_session_state(const SessionResult &result, SessionStates expected)
    {
        const auto &[states, message] = result;
        if (states == expected)
        {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << "会话状态错误：实际=" << static_cast<int>(states) << "，期望=" << static_cast<int>(expected) << "，说明=" << message;
    }

    void expect_open_failure(const OpenSessionResult &result, OpenSessionStates expected)
    {
        EXPECT_TRUE(has_open_state(result, expected));
        EXPECT_TRUE(result.token.empty()) << "创建失败时不应返回 token";
        EXPECT_EQ(result.ttl_ms, 0) << "创建失败时返回的 TTL 应为 0";
    }

    class SessionServiceTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            ASSERT_NE(connection_.get(), nullptr) << "初始化 MySQL 测试连接失败";
            const char *password = std::getenv("DB_PASSWORD");
            ASSERT_NE(password, nullptr) << "请为服务层测试配置 DB_PASSWORD";
            ASSERT_NE(password[0], '\0') << "DB_PASSWORD 不能为空";
            const char *database_name = std::getenv("DB_NAME");
            if (database_name == nullptr || database_name[0] == '\0')
            {
                database_name = "online_game_backend";
            }
            unsigned int timeout_seconds = 5U;
            ASSERT_EQ(mysql_options(connection_.get(), MYSQL_OPT_CONNECT_TIMEOUT, &timeout_seconds), 0) << mysql_error(connection_.get());
            ASSERT_EQ(mysql_options(connection_.get(), MYSQL_OPT_READ_TIMEOUT, &timeout_seconds), 0) << mysql_error(connection_.get());
            ASSERT_EQ(mysql_options(connection_.get(), MYSQL_OPT_WRITE_TIMEOUT, &timeout_seconds), 0) << mysql_error(connection_.get());
            ASSERT_NE(mysql_real_connect(connection_.get(), "127.0.0.1", "p2", password, database_name, 13306U, nullptr, 0), nullptr) << mysql_error(connection_.get());
            ASSERT_TRUE(redis_.ready()) << "Redis 测试连接失败：" << redis_.error_message();
            static std::uint64_t sequence = 0;
            player_id_ = 8'900'000'000'000'000'000ULL + static_cast<std::uint64_t>(::getpid()) * 1000 + ++sequence;
            key_ = "p2:session:player:" + std::to_string(player_id_);
            long long exists = -1;
            ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key_}, exists));
            ASSERT_EQ(exists, 0) << "测试 key 已存在，停止测试以保留原数据：" << key_;
            owns_key_ = true;
            ASSERT_EQ(mysql_query(connection_.get(), "START TRANSACTION"), 0) << mysql_error(connection_.get());
            transaction_started_ = true;
            const PlayerSummaryResult initial = players_.get_player_summary(player_id_);
            ASSERT_EQ(initial.state, RepositoryStates::NotFound) << "测试玩家已存在或查询失败，停止测试：" << initial.error.message;
        }

        void TearDown() override
        {
            if (owns_key_ && redis_.ready())
            {
                RedisCommandResult result = redis_.command({"DEL", key_});
                EXPECT_EQ(result.states, RedisCommandStates::Ok) << "清理测试 key 失败：" << result.message;
                if (result.reply)
                {
                    EXPECT_EQ(result.reply->type, REDIS_REPLY_INTEGER) << "DEL 回复类型错误";
                }
                else
                {
                    ADD_FAILURE() << "清理测试 key 时没有收到回复";
                }
            }
            if (transaction_started_)
            {
                EXPECT_EQ(mysql_query(connection_.get(), "ROLLBACK"), 0) << "回滚测试玩家失败：" << mysql_error(connection_.get());
            }
        }

        void create_player()
        {
            const RepositoryResult result = players_.create_player(player_id_);
            ASSERT_EQ(result.state, RepositoryStates::Success) << "创建事务内测试玩家失败：" << result.error.message;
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
            ASSERT_GT(deadline, 0) << "测试会话必须存在并具有到期时间";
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
            EXPECT_LE(ttl, maximum_ms) << "TTL 过长，请检查毫秒单位或旧 TTL 是否被保留";
        }

        void expect_unchanged_session(const std::string &token, long long expected_deadline)
        {
            ASSERT_NO_FATAL_FAILURE(expect_token(token));
            long long deadline = 0;
            ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
            EXPECT_EQ(deadline, expected_deadline) << "失败的请求改变了已有会话的到期时间";
        }

        void expect_open_success(const OpenSessionResult &result, std::int64_t expected_ttl)
        {
            ASSERT_TRUE(has_open_state(result, OpenSessionStates::Success));
            ASSERT_EQ(result.token.size(), 64U) << "新 token 应由 32 个随机字节编码为 64 个十六进制字符";
            for (const char digit : result.token)
            {
                EXPECT_TRUE((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f')) << "token 包含非十六进制字符";
            }
            EXPECT_EQ(result.ttl_ms, expected_ttl) << "返回的设定 TTL 错误";
            EXPECT_TRUE(result.message.empty()) << "创建成功时不应包含错误说明";
            ASSERT_NO_FATAL_FAILURE(expect_token(result.token));
        }

        MysqlConnection connection_{mysql_init(nullptr)};
        PlayerRepository players_{connection_.get()};
        RedisClient redis_{"127.0.0.1", 16379, timeval{1, 0}};
        SessionStore sessions_{redis_};
        SessionService service_{players_, sessions_};
        std::uint64_t player_id_{0};
        std::string key_;
        bool owns_key_{false};
        bool transaction_started_{false};
    };

    TEST_F(SessionServiceTest, OpenCreatesTokenAndTtl)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        const OpenSessionResult result = service_.open_session(player_id_, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(result, 60000));
        ASSERT_NO_FATAL_FAILURE(expect_ttl(50000, 60000));
        EXPECT_TRUE(has_session_state(sessions_.validate_session(player_id_, result.token), SessionStates::Success));
    }

    TEST_F(SessionServiceTest, OpenReplacesExistingSession)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        const OpenSessionResult first = service_.open_session(player_id_, 120000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(first, 120000));
        const OpenSessionResult second = service_.open_session(player_id_, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(second, 60000));
        EXPECT_NE(first.token, second.token) << "重复创建应生成新 token";
        EXPECT_TRUE(has_session_state(sessions_.validate_session(player_id_, first.token), SessionStates::InvalidSession));
        EXPECT_TRUE(has_session_state(sessions_.validate_session(player_id_, second.token), SessionStates::Success));
        expect_ttl(50000, 60000);
    }

    TEST_F(SessionServiceTest, MissingPlayerDoesNotCreateSession)
    {
        expect_open_failure(service_.open_session(player_id_, 60000), OpenSessionStates::PlayerNotFound);
        long long exists = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key_}, exists));
        EXPECT_EQ(exists, 0) << "玩家不存在时不应创建 Redis 会话";
    }

    TEST_F(SessionServiceTest, MissingPlayerPreservesExistingRedisSession)
    {
        // 构造只有 Redis 残留会话、MySQL 中不存在玩家的状态。
        ASSERT_TRUE(has_session_state(sessions_.replace_session(player_id_, "old-token", 300000), SessionStates::Success));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        expect_open_failure(service_.open_session(player_id_, 60000), OpenSessionStates::PlayerNotFound);
        expect_unchanged_session("old-token", deadline);
    }

    TEST_F(SessionServiceTest, InvalidTtlPreservesExistingSession)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        const OpenSessionResult opened = service_.open_session(player_id_, 120000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(opened, 120000));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        expect_open_failure(service_.open_session(player_id_, 0), OpenSessionStates::InvalidArgument);
        ASSERT_NO_FATAL_FAILURE(expect_unchanged_session(opened.token, deadline));
        expect_open_failure(service_.open_session(player_id_, -1000), OpenSessionStates::InvalidArgument);
        expect_unchanged_session(opened.token, deadline);
    }

    TEST_F(SessionServiceTest, MissingMysqlConnectionPreservesExistingSession)
    {
        ASSERT_TRUE(has_session_state(sessions_.replace_session(player_id_, "old-token", 300000), SessionStates::Success));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        // 空连接是受控失败输入，不模拟真实 MySQL 服务停机。
        PlayerRepository unavailable_players(nullptr);
        SessionService unavailable_service(unavailable_players, sessions_);
        expect_open_failure(unavailable_service.open_session(player_id_, 60000), OpenSessionStates::Unavailable);
        expect_unchanged_session("old-token", deadline);
    }

    TEST_F(SessionServiceTest, UnavailableRedisReturnsNoToken)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        RedisClient unavailable_redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(unavailable_redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore unavailable_sessions(unavailable_redis);
        SessionService unavailable_service(players_, unavailable_sessions);
        expect_open_failure(unavailable_service.open_session(player_id_, 60000), OpenSessionStates::Unavailable);
        long long exists = -1;
        ASSERT_NO_FATAL_FAILURE(read_integer({"EXISTS", key_}, exists));
        EXPECT_EQ(exists, 0) << "写入不可用连接时不应在其他连接上创建会话";
    }

    TEST_F(SessionServiceTest, MissingPlayerIsReportedBeforeUnavailableRedis)
    {
        RedisClient unavailable_redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(unavailable_redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore unavailable_sessions(unavailable_redis);
        SessionService unavailable_service(players_, unavailable_sessions);
        expect_open_failure(unavailable_service.open_session(player_id_, 60000), OpenSessionStates::PlayerNotFound);
    }

    TEST_F(SessionServiceTest, ValidateDelegatesToStore)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        const OpenSessionResult opened = service_.open_session(player_id_, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(opened, 60000));
        EXPECT_TRUE(has_session_state(service_.validate_session(player_id_, opened.token), SessionStates::Success));
        EXPECT_TRUE(has_session_state(service_.validate_session(player_id_, "wrong-token"), SessionStates::InvalidSession));
        EXPECT_TRUE(has_session_state(service_.validate_session(player_id_, ""), SessionStates::InvalidArgument));
    }

    TEST_F(SessionServiceTest, RenewDelegatesToStore)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        const OpenSessionResult opened = service_.open_session(player_id_, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(opened, 60000));
        ASSERT_TRUE(has_session_state(service_.renew_session(player_id_, opened.token, 120000), SessionStates::Success));
        ASSERT_NO_FATAL_FAILURE(expect_ttl(110000, 120000));
        long long deadline = 0;
        ASSERT_NO_FATAL_FAILURE(read_deadline(deadline));
        EXPECT_TRUE(has_session_state(service_.renew_session(player_id_, "wrong-token", 60000), SessionStates::InvalidSession));
        expect_unchanged_session(opened.token, deadline);
    }

    TEST_F(SessionServiceTest, RecreatedServiceSeesExistingSession)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        OpenSessionResult opened;
        {
            SessionService creator(players_, sessions_);
            opened = creator.open_session(player_id_, 60000);
            ASSERT_NO_FATAL_FAILURE(expect_open_success(opened, 60000));
        }
        // 只重复构造和析构业务对象；底层连接与测试进程保持存活。
        for (int i = 0; i < 3; ++i)
        {
            SessionService recreated(players_, sessions_);
            EXPECT_TRUE(has_session_state(recreated.validate_session(player_id_, opened.token), SessionStates::Success)) << "第 " << i << " 次重建业务对象后验证失败";
        }
        expect_token(opened.token);
    }

    TEST_F(SessionServiceTest, ReopenAfterSessionKeyLoss)
    {
        ASSERT_NO_FATAL_FAILURE(create_player());
        const OpenSessionResult first = service_.open_session(player_id_, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(first, 60000));
        // 仅删除本用例的会话 key，构造受控丢失；不执行 FLUSHDB。
        long long removed = 0;
        ASSERT_NO_FATAL_FAILURE(read_integer({"DEL", key_}, removed));
        ASSERT_EQ(removed, 1) << "删除测试会话 key 失败";
        EXPECT_TRUE(has_session_state(service_.validate_session(player_id_, first.token), SessionStates::InvalidSession));
        const OpenSessionResult second = service_.open_session(player_id_, 60000);
        ASSERT_NO_FATAL_FAILURE(expect_open_success(second, 60000));
        EXPECT_NE(first.token, second.token) << "会话 key 丢失后重新创建应生成新 token";
        EXPECT_TRUE(has_session_state(service_.validate_session(player_id_, first.token), SessionStates::InvalidSession));
        EXPECT_TRUE(has_session_state(service_.validate_session(player_id_, second.token), SessionStates::Success));
    }

    TEST(SessionServiceFailureTest, InvalidTtlIsRejectedBeforeUnavailableDependencies)
    {
        PlayerRepository players(nullptr);
        RedisClient redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore sessions(redis);
        SessionService service(players, sessions);
        expect_open_failure(service.open_session(77, 0), OpenSessionStates::InvalidArgument);
        expect_open_failure(service.open_session(77, -1000), OpenSessionStates::InvalidArgument);
    }

    TEST(SessionServiceFailureTest, MissingMysqlConnectionReturnsUnavailable)
    {
        PlayerRepository players(nullptr);
        RedisClient redis("127.0.0.1", 0, timeval{0, 100000});
        ASSERT_FALSE(redis.ready()) << "测试预期本机端口 0 无法建立 Redis 连接";
        SessionStore sessions(redis);
        SessionService service(players, sessions);
        expect_open_failure(service.open_session(77, 60000), OpenSessionStates::Unavailable);
    }
}

int main(int argc, char **argv)
{
    if (mysql_library_init(0, nullptr, nullptr) != 0)
    {
        std::cerr << "初始化 MySQL 客户端库失败\n";
        return 1;
    }
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    mysql_library_end();
    return result;
}

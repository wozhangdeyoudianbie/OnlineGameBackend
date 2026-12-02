#include "lobby/lobby_service.h"
#include "player_data/player_service.h"
#include "storage/mysql/mysql_RAII.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace
{
    void expect_redis_ok(const RedisCommandResult &result)
    {
        ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
        ASSERT_TRUE(result.reply) << "Redis 未返回回复";
        ASSERT_EQ(result.reply->type, REDIS_REPLY_STATUS) << "Redis 应返回状态回复";
        ASSERT_NE(result.reply->str, nullptr);
        ASSERT_EQ(std::string(result.reply->str, result.reply->len), "OK");
    }

    void read_redis_integer(RedisClient &redis, const std::vector<std::string> &arguments, long long &value)
    {
        const auto result = redis.command(arguments);
        ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
        ASSERT_TRUE(result.reply);
        ASSERT_EQ(result.reply->type, REDIS_REPLY_INTEGER);
        value = result.reply->integer;
    }

    class OwnedRedisKeysCleanup final
    {
    public:
        OwnedRedisKeysCleanup(RedisClient &redis, std::vector<std::string> keys) : redis_(redis), keys_(std::move(keys))
        {
        }

        ~OwnedRedisKeysCleanup()
        {
            for (const auto &key : keys_)
            {
                const auto result = redis_.command({"DEL", key});
                EXPECT_EQ(result.states, RedisCommandStates::Ok) << "清理隔离库测试键失败：" << result.message;
            }
        }
        OwnedRedisKeysCleanup(const OwnedRedisKeysCleanup &) = delete;
        OwnedRedisKeysCleanup &operator=(const OwnedRedisKeysCleanup &) = delete;
    private:
        RedisClient &redis_;
        std::vector<std::string> keys_;
    };

    class PlayerServiceTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            ASSERT_NE(connection_.get(), nullptr);
            const char *password = std::getenv("DB_PASSWORD");
            ASSERT_NE(password, nullptr) << "请配置 DB_PASSWORD";
            const char *database = std::getenv("DB_NAME");
            if (database == nullptr || database[0] == '\0')
            {
                database = "online_game_backend";
            }
            unsigned int timeout = 5;
            ASSERT_EQ(mysql_options(connection_.get(), MYSQL_OPT_CONNECT_TIMEOUT, &timeout), 0);
            ASSERT_EQ(mysql_options(connection_.get(), MYSQL_OPT_READ_TIMEOUT, &timeout), 0);
            ASSERT_EQ(mysql_options(connection_.get(), MYSQL_OPT_WRITE_TIMEOUT, &timeout), 0);
            ASSERT_NE(mysql_real_connect(connection_.get(), "127.0.0.1", "p2", password,
                      database, 13306U, nullptr, 0), nullptr) << mysql_error(connection_.get());
            ASSERT_TRUE(redis_.ready()) << redis_.error_message();
            static std::uint64_t sequence = 0;
            const auto number = ++sequence;
            winner_id_ = 8'600'000'000'000'000'000ULL + static_cast<std::uint64_t>(::getpid()) * 1000 + number * 2;
            loser_id_ = winner_id_ + 1;
            match_id_ = "PS-M-" + std::to_string(::getpid()) + "-" + std::to_string(number);
            request_ = {"PS-R-" + match_id_, match_id_, winner_id_, loser_id_};
            player_ids_ = std::to_string(winner_id_) + "," + std::to_string(loser_id_);
            summary_key_ = "p2:summary:" + std::to_string(winner_id_);
            const std::vector<std::string> keys{
                summary_key_, "p2:summary:" + std::to_string(loser_id_),
                "p2:session:player:" + std::to_string(winner_id_)};
            for (const auto &key : keys)
            {
                auto result = redis_.command({"EXISTS", key});
                ASSERT_EQ(result.states, RedisCommandStates::Ok) << result.message;
                ASSERT_TRUE(result.reply);
                ASSERT_EQ(result.reply->type, REDIS_REPLY_INTEGER);
                ASSERT_EQ(result.reply->integer, 0) << "保留已有测试键：" << key;
                owned_keys_.push_back(key);
            }
            ASSERT_NO_FATAL_FAILURE(execute("INSERT INTO players (player_id) VALUES (" +
                                    std::to_string(winner_id_) + "),(" + std::to_string(loser_id_) + ")"));
            owns_players_ = true;
            ASSERT_NO_FATAL_FAILURE(execute("INSERT INTO matches (match_id,create_request_id) VALUES ('" +
                                    match_id_ + "','PS-C-" + match_id_ + "')"));
            owns_match_ = true;
            ASSERT_NO_FATAL_FAILURE(execute("INSERT INTO match_players (match_id,player_id) VALUES ('" +
                                    match_id_ + "'," + std::to_string(winner_id_) + "),('" +
                                    match_id_ + "'," + std::to_string(loser_id_) + ")"));
            ASSERT_NO_FATAL_FAILURE(execute("INSERT INTO active_assignments (match_id,player_id) VALUES ('" +
                                    match_id_ + "'," + std::to_string(winner_id_) + "),('" +
                                    match_id_ + "'," + std::to_string(loser_id_) + ")"));
            ASSERT_EQ(session_store_.replace_session(winner_id_, token_, 60000).states, SessionStates::Success);
        }

        void TearDown() override
        {
            if (!owned_acl_user_.empty())
            {
                const auto removed = redis_.command({"ACL", "DELUSER", owned_acl_user_});
                EXPECT_EQ(removed.states, RedisCommandStates::Ok) << "清理测试专用 Redis 用户失败：" << removed.message;
                EXPECT_TRUE(removed.reply);
                if (removed.reply)
                {
                    EXPECT_EQ(removed.reply->type, REDIS_REPLY_INTEGER);
                    EXPECT_EQ(removed.reply->integer, 1);
                }
            }
            for (const auto &key : owned_keys_)
            {
                auto result = redis_.command({"DEL", key});
                EXPECT_EQ(result.states, RedisCommandStates::Ok) << result.message;
            }
            if (owns_players_)
            {
                EXPECT_EQ(mysql_rollback(connection_.get()), 0);
                if (owns_match_)
                {
                    for (const std::string table : {"result_requests", "active_assignments", "match_players", "matches"})
                    {
                        execute("DELETE FROM " + table + " WHERE match_id = '" + match_id_ + "'");
                    }
                }
                execute("DELETE FROM players WHERE player_id IN (" + player_ids_ + ")");
            }
        }

        void execute(const std::string &sql)
        {
            ASSERT_EQ(mysql_query(connection_.get(), sql.c_str()), 0) << mysql_error(connection_.get());
        }

        void expect_scalar(const std::string &sql, const std::string &expected)
        {
            ASSERT_NO_FATAL_FAILURE(execute(sql));
            std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> rows(mysql_store_result(connection_.get()), mysql_free_result);
            ASSERT_TRUE(rows) << mysql_error(connection_.get());
            const MYSQL_ROW row = mysql_fetch_row(rows.get());
            ASSERT_NE(row, nullptr);
            ASSERT_NE(row[0], nullptr);
            EXPECT_EQ(std::string(row[0]), expected);
        }

        void cache_both_players()
        {
            for (const auto id : {winner_id_, loser_id_})
            {
                const auto result = players_.get_player_summary(id);
                ASSERT_EQ(result.state, RepositoryStates::Success) << result.error.message;
                ASSERT_TRUE(result.summary);
                ASSERT_EQ(cache_.put_summary(*result.summary, 60000).states, SummaryCacheStates::Success);
            }
        }

        void create_restricted_cache_user(const std::vector<std::string> &rules)
        {
            ASSERT_TRUE(owned_acl_user_.empty());
            const std::string username = "p2-cache-test-" + std::to_string(winner_id_);
            const auto existing = redis_.command({"ACL", "GETUSER", username});
            ASSERT_EQ(existing.states, RedisCommandStates::Ok) << existing.message;
            ASSERT_TRUE(existing.reply);
            ASSERT_EQ(existing.reply->type, REDIS_REPLY_NIL) << "同名 Redis 用户已存在，停止以保留已有配置";
            acl_password_ = "local-test-" + match_id_;
            std::vector<std::string> arguments{"ACL", "SETUSER", username, "reset", "on", ">" + acl_password_};
            arguments.insert(arguments.end(), rules.begin(), rules.end());
            owned_acl_user_ = username;
            ASSERT_NO_FATAL_FAILURE(expect_redis_ok(redis_.command(arguments)));
        }

        void authenticate_cache_user(RedisClient &client)
        {
            ASSERT_TRUE(client.ready()) << client.error_message();
            ASSERT_FALSE(owned_acl_user_.empty());
            ASSERT_NO_FATAL_FAILURE(expect_redis_ok(client.command({"AUTH", owned_acl_user_, acl_password_})));
        }

        void expect_invalidated(const SettlementServiceResult &result)
        {
            ASSERT_TRUE(result.winner_cache_result);
            ASSERT_TRUE(result.loser_cache_result);
            EXPECT_EQ(result.winner_cache_result->states, SummaryCacheStates::Success);
            EXPECT_EQ(result.loser_cache_result->states, SummaryCacheStates::Success);
            EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Miss);
            EXPECT_EQ(cache_.get_summary(loser_id_).states, SummaryCacheStates::Miss);
        }

        MysqlConnection connection_{mysql_init(nullptr)};
        PlayerRepository players_{connection_.get()};
        SettlementRepository settlements_{connection_.get()};
        RedisClient redis_{"127.0.0.1", 16379, timeval{1, 0}};
        SessionStore session_store_{redis_};
        SessionService sessions_{players_, session_store_};
        SummaryCache cache_{redis_};
        PlayerService service_{sessions_, players_, settlements_, cache_};
        std::uint64_t winner_id_{0};
        std::uint64_t loser_id_{0};
        std::string match_id_;
        std::string player_ids_;
        std::string summary_key_;
        std::string token_{"player-service-test-token"};
        ReportMatchResultRequest request_;
        std::vector<std::string> owned_keys_;
        std::string owned_acl_user_;
        std::string acl_password_;
        bool owns_players_{false};
        bool owns_match_{false};
    };

    TEST_F(PlayerServiceTest, JoinQueueRecoversAssignmentAfterLobbyRestart)
    {
        MatchQueue queue;
        MatchRepository matches(connection_.get());
        PlayerRepository players(connection_.get());
        SessionService sessions(players, session_store_);
        LobbyService lobby(sessions, queue, matches);
        const QueueObservation before = queue.observe(winner_id_);
        const JoinQueueResult result = lobby.join_queue(winner_id_, token_);
        ASSERT_EQ(result.states, JoinQueueStates::Assigned) << result.message;
        ASSERT_TRUE(result.assignment.has_value());
        EXPECT_EQ(result.assignment->match_id, match_id_);
        EXPECT_EQ(result.assignment->opponent_player_id, loser_id_);
        EXPECT_EQ(queue.observe(winner_id_).revision, before.revision);
    }

    TEST_F(PlayerServiceTest, PairCommitBeforeLobbyRestartRecoversOriginalAssignment)
    {
        const std::string match_filter = " WHERE match_id = '" + match_id_ + "'";
        ASSERT_NO_FATAL_FAILURE(execute("DELETE FROM active_assignments" + match_filter));
        ASSERT_NO_FATAL_FAILURE(execute("DELETE FROM match_players" + match_filter));
        ASSERT_NO_FATAL_FAILURE(execute("DELETE FROM matches" + match_filter));

        const std::string loser_session_key = "p2:session:player:" + std::to_string(loser_id_);
        long long existing_keys = 0;
        ASSERT_NO_FATAL_FAILURE(read_redis_integer(redis_, {"EXISTS", loser_session_key}, existing_keys));
        ASSERT_EQ(existing_keys, 0);
        OwnedRedisKeysCleanup session_cleanup(redis_, {loser_session_key});
        const OpenSessionResult loser_session = sessions_.open_session(loser_id_, 60000);
        ASSERT_EQ(loser_session.states, OpenSessionStates::Success) << loser_session.message;

        const std::string create_request_id = "PS-C-" + match_id_;
        MatchRepository matches(connection_.get());
        {
            MatchQueue queue;
            LobbyService lobby(sessions_, queue, matches);
            ASSERT_EQ(lobby.join_queue(winner_id_, token_).states, JoinQueueStates::Queued);
            ASSERT_EQ(lobby.join_queue(loser_id_, loser_session.token).states, JoinQueueStates::Queued);

            const QueueOperationResult paired = queue.try_pair(create_request_id, match_id_);
            ASSERT_EQ(paired.states, QueueOperationStates::Creating);
            ASSERT_TRUE(paired.creation.has_value());
            const CreationIdentity &identity = *paired.creation;
            ASSERT_EQ(identity.first_player_id, winner_id_);
            ASSERT_EQ(identity.second_player_id, loser_id_);
            const CreateMatchRequest request{identity.create_request_id, identity.match_id,
                                             identity.first_player_id, identity.second_player_id};
            const CreateMatchResult created = matches.create_match(request);
            ASSERT_EQ(created.state, CreateMatchStates::Success) << created.error.message;
            // 在处理创建回执前丢弃旧的 Lobby 和队列。
        }

        MatchQueue restarted_queue;
        LobbyService restarted_lobby(sessions_, restarted_queue, matches);
        const JoinQueueResult recovered = restarted_lobby.join_queue(winner_id_, token_);
        ASSERT_EQ(recovered.states, JoinQueueStates::Assigned) << recovered.message;
        ASSERT_TRUE(recovered.assignment.has_value());
        EXPECT_EQ(recovered.assignment->match_id, match_id_);
        EXPECT_EQ(recovered.assignment->opponent_player_id, loser_id_);
        EXPECT_EQ(restarted_queue.try_pair("unexpected-create", "unexpected-match").states,
                  QueueOperationStates::NotEnoughPlayers);
        EXPECT_EQ(restarted_queue.try_cancel(restarted_queue.observe(winner_id_)).states,
                  QueueOperationStates::NotQueued);
    }

    TEST_F(PlayerServiceTest, MatchLifecycleResumesAndSettlesOnce)
    {
        const std::string match_filter = " WHERE match_id = '" + match_id_ + "'";
        ASSERT_NO_FATAL_FAILURE(execute("DELETE FROM active_assignments" + match_filter));
        ASSERT_NO_FATAL_FAILURE(execute("DELETE FROM match_players" + match_filter));
        ASSERT_NO_FATAL_FAILURE(execute("DELETE FROM matches" + match_filter));

        const std::string loser_session_key = "p2:session:player:" + std::to_string(loser_id_);
        long long existing_keys = 0;
        ASSERT_NO_FATAL_FAILURE(read_redis_integer(redis_, {"EXISTS", loser_session_key}, existing_keys));
        ASSERT_EQ(existing_keys, 0);
        OwnedRedisKeysCleanup session_cleanup(redis_, {loser_session_key});
        const auto loser_session = sessions_.open_session(loser_id_, 60000);
        ASSERT_EQ(loser_session.states, OpenSessionStates::Success) << loser_session.message;

        MatchQueue queue;
        MatchRepository matches(connection_.get());
        LobbyService lobby(sessions_, queue, matches);
        ASSERT_EQ(lobby.join_queue(winner_id_, token_).states, JoinQueueStates::Queued);
        ASSERT_EQ(lobby.join_queue(loser_id_, loser_session.token).states, JoinQueueStates::Queued);

        const auto paired = queue.try_pair("PS-C-" + match_id_, match_id_);
        ASSERT_EQ(paired.states, QueueOperationStates::Creating);
        ASSERT_TRUE(paired.creation.has_value());
        const CreationIdentity &identity = *paired.creation;
        ASSERT_EQ(identity.first_player_id, winner_id_);
        ASSERT_EQ(identity.second_player_id, loser_id_);
        const CreateMatchRequest create{identity.create_request_id, identity.match_id,
                                        identity.first_player_id, identity.second_player_id};
        ASSERT_EQ(matches.create_match(create).state, CreateMatchStates::Success);
        ASSERT_EQ(queue.resolve_creation(identity, CreationResolution::ConfirmedCreated).states,
                  QueueOperationStates::Assigned);

        // 测试夹具保存 request_。模拟器暂停期间，玩家仍能取回原分配。
        const auto retry_join = lobby.join_queue(winner_id_, token_);
        ASSERT_EQ(retry_join.states, JoinQueueStates::Assigned);
        ASSERT_TRUE(retry_join.assignment.has_value());
        EXPECT_EQ(retry_join.assignment->match_id, match_id_);

        const auto before = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(before.states, SummaryQueryStates::Success);
        ASSERT_TRUE(before.summary.has_value());
        ASSERT_TRUE(before.summary->active_match_id.has_value());
        EXPECT_EQ(*before.summary->active_match_id, match_id_);

        // 模拟器恢复，重放夹具保留的同一份上报。
        ASSERT_EQ(service_.report_match_result(request_).settlement_result.state, SettlementStates::Success);
        ASSERT_EQ(service_.report_match_result(request_).settlement_result.state, SettlementStates::Replayed);

        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT win_count FROM players WHERE player_id = " +
                                              std::to_string(winner_id_), "1"));
        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT loss_count FROM players WHERE player_id = " +
                                              std::to_string(loser_id_), "1"));
        EXPECT_EQ(matches.get_pending_assignment(loser_id_).state, GetPendingAssignmentStates::NotFound);

        const auto after = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(after.states, SummaryQueryStates::Success);
        ASSERT_TRUE(after.summary.has_value());
        EXPECT_FALSE(after.summary->active_match_id.has_value());

        const auto history = players_.get_match_history(winner_id_);
        ASSERT_EQ(history.state, RepositoryStates::Success);
        ASSERT_EQ(history.matches.size(), 1U);
        EXPECT_EQ(history.matches.front().match_id, match_id_);
        EXPECT_EQ(history.matches.front().state, 1U);

        EXPECT_EQ(lobby.join_queue(winner_id_, token_).states, JoinQueueStates::Queued);
    }

    TEST_F(PlayerServiceTest, CacheHitWorksWithoutMysqlConnection)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        PlayerRepository disconnected_players(nullptr);
        SessionService sessions(disconnected_players, session_store_);
        PlayerService service(sessions, disconnected_players, settlements_, cache_);
        const auto result = service.get_player_summary(winner_id_, token_);
        ASSERT_EQ(result.states, SummaryQueryStates::Success) << result.message;
        ASSERT_TRUE(result.summary);
        EXPECT_EQ(result.summary->player_id, winner_id_);
        EXPECT_EQ(result.summary->active_match_id, match_id_);
    }

    TEST_F(PlayerServiceTest, CacheMissReadsMysqlAndRefillsWithTtl)
    {
        const auto result = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(result.states, SummaryQueryStates::Success) << result.message;
        ASSERT_TRUE(result.summary);
        EXPECT_EQ(result.summary->active_match_id, match_id_);
        const auto cached = cache_.get_summary(winner_id_);
        ASSERT_EQ(cached.states, SummaryCacheStates::Success) << cached.message;
        ASSERT_TRUE(cached.summary);
        EXPECT_EQ(cached.summary->created_at, result.summary->created_at);
        auto ttl = redis_.command({"PTTL", summary_key_});
        ASSERT_EQ(ttl.states, RedisCommandStates::Ok);
        ASSERT_TRUE(ttl.reply);
        ASSERT_EQ(ttl.reply->type, REDIS_REPLY_INTEGER);
        EXPECT_GT(ttl.reply->integer, 0);
        EXPECT_LE(ttl.reply->integer, 30000);
    }

    TEST_F(PlayerServiceTest, InvalidSessionCannotReadCachedSummary)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const auto result = service_.get_player_summary(winner_id_, "wrong-token");
        EXPECT_EQ(result.states, SummaryQueryStates::InvalidSession);
        EXPECT_FALSE(result.summary);
    }

    TEST_F(PlayerServiceTest, UnavailableSessionRejectsCachedSummary)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        RedisClient unavailable("127.0.0.1", 0, timeval{0, 100000});
        SessionStore store(unavailable);
        SessionService sessions(players_, store);
        PlayerService service(sessions, players_, settlements_, cache_);
        const auto result = service.get_player_summary(winner_id_, token_);
        EXPECT_EQ(result.states, SummaryQueryStates::Unavailable);
        EXPECT_FALSE(result.summary);
    }

    TEST_F(PlayerServiceTest, UnavailableCacheStillReturnsMysqlSummary)
    {
        RedisClient unavailable("127.0.0.1", 0, timeval{0, 100000});
        SummaryCache cache(unavailable);
        PlayerService service(sessions_, players_, settlements_, cache);
        const auto result = service.get_player_summary(winner_id_, token_);
        ASSERT_EQ(result.states, SummaryQueryStates::Success) << result.message;
        ASSERT_TRUE(result.summary);
        EXPECT_EQ(result.summary->active_match_id, match_id_);
        EXPECT_FALSE(result.message.empty());
    }

    TEST_F(PlayerServiceTest, CorruptCacheFallsBackAndIsReplaced)
    {
        auto written = redis_.command({"SET", summary_key_, "broken-cache"});
        ASSERT_EQ(written.states, RedisCommandStates::Ok);
        const auto result = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(result.states, SummaryQueryStates::Success) << result.message;
        ASSERT_TRUE(result.summary);
        EXPECT_EQ(result.summary->active_match_id, match_id_);
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Success);
    }

    TEST_F(PlayerServiceTest, SuccessfulSettlementInvalidatesBothSummaries)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const auto result = service_.report_match_result(request_);
        ASSERT_EQ(result.settlement_result.state, SettlementStates::Success) << result.settlement_result.error.message;
        ASSERT_NO_FATAL_FAILURE(expect_invalidated(result));
        const auto summary = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(summary.states, SummaryQueryStates::Success) << summary.message;
        ASSERT_TRUE(summary.summary);
        EXPECT_FALSE(summary.summary->active_match_id);
    }

    TEST_F(PlayerServiceTest, ReplayRetriesInvalidationWithoutApplyingSettlementTwice)
    {
        ASSERT_EQ(service_.report_match_result(request_).settlement_result.state, SettlementStates::Success);
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const auto replay = service_.report_match_result(request_);
        ASSERT_EQ(replay.settlement_result.state, SettlementStates::Replayed) << replay.settlement_result.error.message;
        ASSERT_NO_FATAL_FAILURE(expect_invalidated(replay));
        expect_scalar("SELECT win_count FROM players WHERE player_id = " + std::to_string(winner_id_), "1");
        expect_scalar("SELECT loss_count FROM players WHERE player_id = " + std::to_string(loser_id_), "1");
    }

    TEST_F(PlayerServiceTest, CacheFailurePreservesSuccessAndReplayCanRepairInvalidation)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        RedisClient unavailable("127.0.0.1", 0, timeval{0, 100000});
        SummaryCache cache(unavailable);
        PlayerService service(sessions_, players_, settlements_, cache);
        const auto result = service.report_match_result(request_);
        ASSERT_EQ(result.settlement_result.state, SettlementStates::Success);
        ASSERT_TRUE(result.winner_cache_result);
        ASSERT_TRUE(result.loser_cache_result);
        EXPECT_EQ(result.winner_cache_result->states, SummaryCacheStates::Unavailable);
        EXPECT_EQ(result.loser_cache_result->states, SummaryCacheStates::Unavailable);
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Success);
        const auto replay = service_.report_match_result(request_);
        ASSERT_EQ(replay.settlement_result.state, SettlementStates::Replayed);
        expect_invalidated(replay);
    }

    TEST_F(PlayerServiceTest, ConflictLeavesCachedSummariesUntouched)
    {
        ASSERT_EQ(service_.report_match_result(request_).settlement_result.state, SettlementStates::Success);
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        auto conflicting = request_;
        conflicting.winner_player_id = loser_id_;
        conflicting.loser_player_id = winner_id_;
        const auto result = service_.report_match_result(conflicting);
        EXPECT_EQ(result.settlement_result.state, SettlementStates::RequestConflict);
        EXPECT_FALSE(result.winner_cache_result);
        EXPECT_FALSE(result.loser_cache_result);
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Success);
        EXPECT_EQ(cache_.get_summary(loser_id_).states, SummaryCacheStates::Success);
    }

    TEST_F(PlayerServiceTest, RollbackPreservesCachesAndDatabaseState)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const auto result = service_.report_match_result(request_, SettlementFaultPoint::BeforeCommit);
        EXPECT_EQ(result.settlement_result.state, SettlementStates::SqlError);
        EXPECT_FALSE(result.winner_cache_result);
        EXPECT_FALSE(result.loser_cache_result);
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Success);
        EXPECT_EQ(cache_.get_summary(loser_id_).states, SummaryCacheStates::Success);
        expect_scalar("SELECT win_count FROM players WHERE player_id = " + std::to_string(winner_id_), "0");
        expect_scalar("SELECT COUNT(*) FROM active_assignments WHERE match_id = '" + match_id_ + "'", "2");
    }

    TEST_F(PlayerServiceTest, UnknownCommitInvalidatesConservativelyAndKeepsUnknownState)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const auto result = service_.report_match_result(request_, SettlementFaultPoint::CommitAckLost);
        EXPECT_EQ(result.settlement_result.state, SettlementStates::CommitOutcomeUnknown);
        EXPECT_FALSE(result.settlement_result.settlement);
        ASSERT_NO_FATAL_FAILURE(expect_invalidated(result));
        const auto retry = service_.report_match_result(request_);
        EXPECT_EQ(retry.settlement_result.state, SettlementStates::Replayed);
        ASSERT_NO_FATAL_FAILURE(expect_invalidated(retry));
        expect_scalar("SELECT win_count FROM players WHERE player_id = " + std::to_string(winner_id_), "1");
    }

    TEST_F(PlayerServiceTest, InvalidQueryArgumentsReturnNoSummary)
    {
        const auto invalid_id = service_.get_player_summary(0, token_);
        EXPECT_EQ(invalid_id.states, SummaryQueryStates::InvalidArgument);
        EXPECT_FALSE(invalid_id.summary);
        const auto empty_token = service_.get_player_summary(winner_id_, "");
        EXPECT_EQ(empty_token.states, SummaryQueryStates::InvalidArgument);
        EXPECT_FALSE(empty_token.summary);
    }

    TEST_F(PlayerServiceTest, MysqlUnavailableOnCacheMissReturnsUnavailable)
    {
        ASSERT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Miss);
        PlayerRepository disconnected_players(nullptr);
        PlayerService service(sessions_, disconnected_players, settlements_, cache_);
        const auto result = service.get_player_summary(winner_id_, token_);
        EXPECT_EQ(result.states, SummaryQueryStates::Unavailable) << result.message;
        EXPECT_FALSE(result.summary);
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Miss) << "MySQL 失败不能回填伪造摘要";
    }

    TEST_F(PlayerServiceTest, ValidSessionForMissingPlayerReturnsPlayerNotFound)
    {
        const std::uint64_t missing_id = winner_id_ + 500;
        const auto missing = players_.get_player_summary(missing_id);
        ASSERT_EQ(missing.state, RepositoryStates::NotFound) << "测试要求该玩家不存在：" << missing.error.message;
        const std::vector<std::string> keys{"p2:session:player:" + std::to_string(missing_id), "p2:summary:" + std::to_string(missing_id)};
        for (const auto &key : keys)
        {
            long long exists = -1;
            ASSERT_NO_FATAL_FAILURE(read_redis_integer(redis_, {"EXISTS", key}, exists));
            ASSERT_EQ(exists, 0) << "测试键已存在，停止以保留原数据：" << key;
            owned_keys_.push_back(key);
        }
        ASSERT_EQ(session_store_.replace_session(missing_id, token_, 60000).states, SessionStates::Success);
        const auto result = service_.get_player_summary(missing_id, token_);
        EXPECT_EQ(result.states, SummaryQueryStates::PlayerNotFound) << result.message;
        EXPECT_FALSE(result.summary);
        EXPECT_EQ(cache_.get_summary(missing_id).states, SummaryCacheStates::Miss);
    }

    TEST_F(PlayerServiceTest, ReadableCacheMissAndDeniedRefillStillReturnMysqlSummary)
    {
        ASSERT_NO_FATAL_FAILURE(create_restricted_cache_user({"~" + summary_key_, "+get"}));
        RedisClient restricted("127.0.0.1", 16379, timeval{1, 0});
        ASSERT_NO_FATAL_FAILURE(authenticate_cache_user(restricted));
        SummaryCache read_only_cache(restricted);
        ASSERT_EQ(read_only_cache.get_summary(winner_id_).states, SummaryCacheStates::Miss);
        PlayerService service(sessions_, players_, settlements_, read_only_cache);
        const auto result = service.get_player_summary(winner_id_, token_);
        ASSERT_EQ(result.states, SummaryQueryStates::Success) << result.message;
        ASSERT_TRUE(result.summary);
        EXPECT_EQ(result.summary->player_id, winner_id_);
        EXPECT_EQ(result.summary->active_match_id, match_id_);
        EXPECT_FALSE(result.message.empty()) << "应保留回填失败诊断";
        EXPECT_EQ(read_only_cache.get_summary(winner_id_).states, SummaryCacheStates::Miss) << "GET 连接应保持可用，SET 权限被拒绝";
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Miss) << "被拒绝的回填不能产生缓存";
        EXPECT_EQ(session_store_.validate_session(winner_id_, token_).states, SessionStates::Success);
    }

    TEST_F(PlayerServiceTest, WinnerDeletionDeniedStillDeletesLoserAndPreservesSettlement)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const std::string loser_key = "p2:summary:" + std::to_string(loser_id_);
        ASSERT_NO_FATAL_FAILURE(create_restricted_cache_user({"~" + loser_key, "+del"}));
        RedisClient restricted("127.0.0.1", 16379, timeval{1, 0});
        ASSERT_NO_FATAL_FAILURE(authenticate_cache_user(restricted));
        SummaryCache restricted_cache(restricted);
        PlayerService service(sessions_, players_, settlements_, restricted_cache);
        const auto result = service.report_match_result(request_);
        ASSERT_EQ(result.settlement_result.state, SettlementStates::Success) << result.settlement_result.error.message;
        ASSERT_TRUE(result.winner_cache_result);
        ASSERT_TRUE(result.loser_cache_result);
        EXPECT_EQ(result.winner_cache_result->states, SummaryCacheStates::StorageError);
        EXPECT_EQ(result.loser_cache_result->states, SummaryCacheStates::Success);
        EXPECT_EQ(cache_.get_summary(winner_id_).states, SummaryCacheStates::Success);
        EXPECT_EQ(cache_.get_summary(loser_id_).states, SummaryCacheStates::Miss) << "第一名玩家删除失败后仍需实际删除第二名玩家缓存";
        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT win_count FROM players WHERE player_id = " + std::to_string(winner_id_), "1"));
        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT loss_count FROM players WHERE player_id = " + std::to_string(loser_id_), "1"));
        const auto replay = service_.report_match_result(request_);
        ASSERT_EQ(replay.settlement_result.state, SettlementStates::Replayed);
        ASSERT_NO_FATAL_FAILURE(expect_invalidated(replay));
        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT win_count FROM players WHERE player_id = " + std::to_string(winner_id_), "1"));
    }

    TEST_F(PlayerServiceTest, IsolatedRedisFlushRequiresNewSessionAndPreservesMysqlFacts)
    {
        RedisClient isolated("127.0.0.1", 16379, timeval{1, 0});
        ASSERT_TRUE(isolated.ready()) << isolated.error_message();
        const char *database_value = std::getenv("P2_TEST_REDIS_DB");
        const int database = database_value != nullptr ? std::stoi(database_value) : 15;
        ASSERT_GT(database, 0) << "清空实验必须使用独立的非零 Redis 数据库";
        ASSERT_NO_FATAL_FAILURE(expect_redis_ok(isolated.command({"SELECT", std::to_string(database)})));
        long long database_size = -1;
        ASSERT_NO_FATAL_FAILURE(read_redis_integer(isolated, {"DBSIZE"}, database_size));
        ASSERT_EQ(database_size, 0) << "隔离库已有数据，停止清空实验；请选择空的专用测试库";
        const std::string session_key = "p2:session:player:" + std::to_string(winner_id_);
        OwnedRedisKeysCleanup cleanup(isolated, {session_key, summary_key_});
        ASSERT_EQ(service_.report_match_result(request_).settlement_result.state, SettlementStates::Success);
        SessionStore isolated_store(isolated);
        SessionService isolated_sessions(players_, isolated_store);
        SummaryCache isolated_cache(isolated);
        PlayerService isolated_service(isolated_sessions, players_, settlements_, isolated_cache);
        const auto first_session = isolated_sessions.open_session(winner_id_, 60000);
        ASSERT_EQ(first_session.states, OpenSessionStates::Success) << first_session.message;
        ASSERT_FALSE(first_session.token.empty());
        const auto before = isolated_service.get_player_summary(winner_id_, first_session.token);
        ASSERT_EQ(before.states, SummaryQueryStates::Success) << before.message;
        ASSERT_TRUE(before.summary);
        ASSERT_FALSE(before.summary->active_match_id);
        ASSERT_EQ(isolated_cache.get_summary(winner_id_).states, SummaryCacheStates::Success);
        // 在同一 Lua 调用内确认库中只有本测试的两个键，然后同步清空选中的隔离库。
        const std::string flush_script =
            "if redis.call('DBSIZE') ~= #KEYS then return redis.error_reply('unexpected keys in isolated test db') end "
            "for _,key in ipairs(KEYS) do if redis.call('EXISTS',key) ~= 1 then return redis.error_reply('missing owned test key') end end "
            "return redis.call('FLUSHDB','SYNC')";
        ASSERT_NO_FATAL_FAILURE(expect_redis_ok(isolated.command({"EVAL", flush_script, "2", session_key, summary_key_})));
        ASSERT_NO_FATAL_FAILURE(read_redis_integer(isolated, {"DBSIZE"}, database_size));
        ASSERT_EQ(database_size, 0);
        const auto old_session = isolated_service.get_player_summary(winner_id_, first_session.token);
        EXPECT_EQ(old_session.states, SummaryQueryStates::InvalidSession);
        EXPECT_FALSE(old_session.summary);
        EXPECT_EQ(isolated_cache.get_summary(winner_id_).states, SummaryCacheStates::Miss);
        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT win_count FROM players WHERE player_id = " + std::to_string(winner_id_), "1"));
        ASSERT_NO_FATAL_FAILURE(expect_scalar("SELECT loss_count FROM players WHERE player_id = " + std::to_string(loser_id_), "1"));
        const auto second_session = isolated_sessions.open_session(winner_id_, 60000);
        ASSERT_EQ(second_session.states, OpenSessionStates::Success) << second_session.message;
        ASSERT_FALSE(second_session.token.empty());
        EXPECT_NE(second_session.token, first_session.token);
        const auto after = isolated_service.get_player_summary(winner_id_, second_session.token);
        ASSERT_EQ(after.states, SummaryQueryStates::Success) << after.message;
        ASSERT_TRUE(after.summary);
        EXPECT_EQ(after.summary->player_id, before.summary->player_id);
        EXPECT_EQ(after.summary->created_at, before.summary->created_at);
        EXPECT_FALSE(after.summary->active_match_id);
        const auto history = players_.get_match_history(winner_id_);
        ASSERT_EQ(history.state, RepositoryStates::Success) << history.error.message;
        const auto match = std::find_if(history.matches.begin(), history.matches.end(), [this](const MatchHistoryItem &item) { return item.match_id == match_id_; });
        ASSERT_NE(match, history.matches.end()) << "Redis 清空不能破坏 MySQL 中的对局历史";
        EXPECT_EQ(match->state, 1U);
        EXPECT_TRUE(match->completed_at);
        EXPECT_EQ(isolated_service.get_player_summary(winner_id_, first_session.token).states, SummaryQueryStates::InvalidSession);
    }

    TEST_F(PlayerServiceTest, LateOldRefillCanBeStaleUntilItsOwnTtlExpires)
    {
        ASSERT_NO_FATAL_FAILURE(cache_both_players());
        const auto old_read = players_.get_player_summary(winner_id_);
        ASSERT_EQ(old_read.state, RepositoryStates::Success);
        ASSERT_TRUE(old_read.summary);
        ASSERT_EQ(old_read.summary->active_match_id, match_id_);
        const auto settlement = service_.report_match_result(request_);
        ASSERT_EQ(settlement.settlement_result.state, SettlementStates::Success);
        ASSERT_NO_FATAL_FAILURE(expect_invalidated(settlement));
        const auto current = players_.get_player_summary(winner_id_);
        ASSERT_EQ(current.state, RepositoryStates::Success);
        ASSERT_TRUE(current.summary);
        ASSERT_FALSE(current.summary->active_match_id);
        ASSERT_EQ(cache_.put_summary(*old_read.summary, 2000).states, SummaryCacheStates::Success);
        const auto stale = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(stale.states, SummaryQueryStates::Success) << stale.message;
        ASSERT_TRUE(stale.summary);
        EXPECT_EQ(stale.summary->active_match_id, match_id_) << "本用例展示旧回填可能被命中，不能把 cache-aside 当作强一致";
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        bool expired = false;
        while (std::chrono::steady_clock::now() < limit)
        {
            const auto cached = cache_.get_summary(winner_id_);
            if (cached.states == SummaryCacheStates::Miss)
            {
                expired = true;
                break;
            }
            ASSERT_EQ(cached.states, SummaryCacheStates::Success) << cached.message;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(expired) << "旧回填应按自身写入时设置的 TTL 过期";
        const auto fresh = service_.get_player_summary(winner_id_, token_);
        ASSERT_EQ(fresh.states, SummaryQueryStates::Success) << fresh.message;
        ASSERT_TRUE(fresh.summary);
        EXPECT_FALSE(fresh.summary->active_match_id) << "过期后应回源到已清除在局分配的 MySQL 状态";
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

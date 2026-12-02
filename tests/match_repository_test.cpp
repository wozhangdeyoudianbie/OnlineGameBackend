#include "storage/mysql/match_repository.h"
#include "storage/mysql/mysql_RAII.h"

#include <errmsg.h>
#include <gtest/gtest.h>
#include <mysql.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    struct DatabaseConfig
    {
        const char *password{nullptr};
        const char *database_name{"online_game_backend"};
    };

    DatabaseConfig database_config()
    {
        DatabaseConfig config;
        config.password = std::getenv("DB_PASSWORD");

        const char *configured_database = std::getenv("DB_NAME");
        if (configured_database != nullptr && configured_database[0] != '\0')
        {
            config.database_name = configured_database;
        }

        return config;
    }

    class TestDatabaseConnection final
    {
    public:
        TestDatabaseConnection() noexcept : connection_(mysql_init(nullptr))
        {
        }

        TestDatabaseConnection(const TestDatabaseConnection &) = delete;
        TestDatabaseConnection &operator=(const TestDatabaseConnection &) = delete;
        TestDatabaseConnection(TestDatabaseConnection &&) = delete;
        TestDatabaseConnection &operator=(TestDatabaseConnection &&) = delete;

        bool connect(const DatabaseConfig &config)
        {
            MYSQL *raw = connection_.get();
            if (raw == nullptr || config.password == nullptr || config.password[0] == '\0')
            {
                return false;
            }

            unsigned int timeout_seconds = 5U;
            if (mysql_options(raw, MYSQL_OPT_CONNECT_TIMEOUT, &timeout_seconds) != 0)
            {
                return false;
            }

            return mysql_real_connect(
                       raw,
                       "127.0.0.1",
                       "p2",
                       config.password,
                       config.database_name,
                       13306U,
                       nullptr,
                       0) != nullptr;
        }

        MYSQL *get() const noexcept
        {
            return connection_.get();
        }

        std::string error() const
        {
            MYSQL *raw = connection_.get();
            if (raw == nullptr)
            {
                return "mysql_init failed";
            }
            return mysql_error(raw);
        }

    private:
        MysqlConnection connection_;
    };

    std::uint64_t next_seed()
    {
        static std::atomic<std::uint64_t> sequence{0};
        const auto now = static_cast<std::uint64_t>(
            std::chrono::system_clock::now().time_since_epoch().count());
        return now + sequence.fetch_add(16U, std::memory_order_relaxed);
    }

    std::string join_player_ids(const std::vector<std::uint64_t> &player_ids)
    {
        std::string result;
        for (std::size_t index = 0; index < player_ids.size(); ++index)
        {
            if (index != 0)
            {
                result += ", ";
            }
            result += std::to_string(player_ids[index]);
        }
        return result;
    }

    bool execute_sql(MYSQL *connection, const std::string &sql)
    {
        return mysql_query(connection, sql.c_str()) == 0;
    }

    bool insert_players(MYSQL *connection, const std::vector<std::uint64_t> &player_ids)
    {
        if (player_ids.empty())
        {
            return true;
        }

        std::string sql = "INSERT INTO players (player_id) VALUES ";
        for (std::size_t index = 0; index < player_ids.size(); ++index)
        {
            if (index != 0)
            {
                sql += ", ";
            }
            sql += "(" + std::to_string(player_ids[index]) + ")";
        }
        return execute_sql(connection, sql);
    }

    bool insert_persisted_match(
        MYSQL *connection,
        const CreateMatchRequest &request,
        bool insert_second_participant = true,
        bool insert_assignments = true)
    {
        std::string sql =
            "INSERT INTO matches (match_id, create_request_id, state) VALUES ('" +
            request.match_id + "', '" + request.create_request_id + "', 0)";
        if (!execute_sql(connection, sql))
        {
            return false;
        }

        sql =
            "INSERT INTO match_players (match_id, player_id) VALUES ('" +
            request.match_id + "', " + std::to_string(request.first_player_id) + ")";
        if (!execute_sql(connection, sql))
        {
            return false;
        }

        if (insert_second_participant)
        {
            sql =
                "INSERT INTO match_players (match_id, player_id) VALUES ('" +
                request.match_id + "', " + std::to_string(request.second_player_id) + ")";
            if (!execute_sql(connection, sql))
            {
                return false;
            }
        }

        if (!insert_assignments)
        {
            return true;
        }

        sql =
            "INSERT INTO active_assignments (match_id, player_id) VALUES ('" +
            request.match_id + "', " + std::to_string(request.first_player_id) + ")";
        if (!execute_sql(connection, sql))
        {
            return false;
        }

        if (insert_second_participant)
        {
            sql =
                "INSERT INTO active_assignments (match_id, player_id) VALUES ('" +
                request.match_id + "', " + std::to_string(request.second_player_id) + ")";
            if (!execute_sql(connection, sql))
            {
                return false;
            }
        }

        return true;
    }

    class MatchRowsCleanup final
    {
    public:
        MatchRowsCleanup(
            MYSQL *connection,
            std::vector<std::string> match_ids,
            std::vector<std::uint64_t> player_ids)
            : connection_(connection),
            match_ids_(std::move(match_ids)),
            player_ids_(std::move(player_ids))
        {
        }

        ~MatchRowsCleanup() noexcept
        {
            if (connection_ == nullptr)
            {
                return;
            }

            (void)mysql_rollback(connection_);

            for (const std::string &match_id : match_ids_)
            {
                execute("DELETE FROM result_requests WHERE match_id = '" + match_id + "'");
                execute("DELETE FROM active_assignments WHERE match_id = '" + match_id + "'");
                execute("DELETE FROM match_players WHERE match_id = '" + match_id + "'");
                execute("DELETE FROM matches WHERE match_id = '" + match_id + "'");
            }

            if (!player_ids_.empty())
            {
                execute(
                    "DELETE FROM players WHERE player_id IN (" +
                    join_player_ids(player_ids_) + ")");
            }
        }

        MatchRowsCleanup(const MatchRowsCleanup &) = delete;
        MatchRowsCleanup &operator=(const MatchRowsCleanup &) = delete;
        MatchRowsCleanup(MatchRowsCleanup &&) = delete;
        MatchRowsCleanup &operator=(MatchRowsCleanup &&) = delete;

    private:
        void execute(const std::string &sql) noexcept
        {
            if (mysql_query(connection_, sql.c_str()) != 0)
            {
                std::cerr << "[MatchRepository 测试清理失败] "
                    << mysql_error(connection_) << '\n';
            }
        }

        MYSQL *connection_;
        std::vector<std::string> match_ids_;
        std::vector<std::uint64_t> player_ids_;
    };

    struct PersistedFacts
    {
        std::uint64_t matching_match_rows{0};
        std::uint64_t all_match_rows{0};
        std::uint64_t participant_rows{0};
        std::uint64_t matching_participant_rows{0};
        std::uint64_t assignment_rows{0};
        std::uint64_t matching_assignment_rows{0};
    };

    std::optional<PersistedFacts> read_persisted_facts(
        MYSQL *connection,
        const CreateMatchRequest &request)
    {
        const std::string players =
            std::to_string(request.first_player_id) + ", " +
            std::to_string(request.second_player_id);
        const std::string sql =
            "SELECT "
            "(SELECT COUNT(*) FROM matches WHERE match_id = '" + request.match_id +
            "' AND create_request_id = '" + request.create_request_id + "'), "
            "(SELECT COUNT(*) FROM matches WHERE match_id = '" + request.match_id + "'), "
            "(SELECT COUNT(*) FROM match_players WHERE match_id = '" + request.match_id + "'), "
            "(SELECT COUNT(*) FROM match_players WHERE match_id = '" + request.match_id +
            "' AND player_id IN (" + players + ")), "
            "(SELECT COUNT(*) FROM active_assignments WHERE match_id = '" + request.match_id + "'), "
            "(SELECT COUNT(*) FROM active_assignments WHERE match_id = '" + request.match_id +
            "' AND player_id IN (" + players + "))";

        if (mysql_query(connection, sql.c_str()) != 0)
        {
            return std::nullopt;
        }

        using MysqlResultPtr = std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)>;
        MysqlResultPtr result(mysql_store_result(connection), &mysql_free_result);
        if (result == nullptr || mysql_num_fields(result.get()) != 6U ||
            mysql_num_rows(result.get()) != 1U)
        {
            return std::nullopt;
        }

        MYSQL_ROW row = mysql_fetch_row(result.get());
        if (row == nullptr)
        {
            return std::nullopt;
        }

        for (std::size_t index = 0; index < 6U; ++index)
        {
            if (row[index] == nullptr)
            {
                return std::nullopt;
            }
        }

        return PersistedFacts{
            std::strtoull(row[0], nullptr, 10),
            std::strtoull(row[1], nullptr, 10),
            std::strtoull(row[2], nullptr, 10),
            std::strtoull(row[3], nullptr, 10),
            std::strtoull(row[4], nullptr, 10),
            std::strtoull(row[5], nullptr, 10)};
    }

    std::optional<std::uint64_t> read_unsigned_scalar(
        MYSQL *connection,
        const std::string &sql)
    {
        if (mysql_query(connection, sql.c_str()) != 0)
        {
            return std::nullopt;
        }

        using MysqlResultPtr = std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)>;
        MysqlResultPtr result(mysql_store_result(connection), &mysql_free_result);
        if (result == nullptr || mysql_num_fields(result.get()) != 1U ||
            mysql_num_rows(result.get()) != 1U)
        {
            return std::nullopt;
        }

        MYSQL_ROW row = mysql_fetch_row(result.get());
        if (row == nullptr || row[0] == nullptr)
        {
            return std::nullopt;
        }
        return std::strtoull(row[0], nullptr, 10);
    }

    void expect_facts(
        MYSQL *connection,
        const CreateMatchRequest &request,
        std::uint64_t expected_matches,
        std::uint64_t expected_participants,
        std::uint64_t expected_assignments)
    {
        const auto facts = read_persisted_facts(connection, request);
        ASSERT_TRUE(facts.has_value()) << mysql_error(connection);
        EXPECT_EQ(facts->matching_match_rows, expected_matches);
        EXPECT_EQ(facts->all_match_rows, expected_matches);
        EXPECT_EQ(facts->participant_rows, expected_participants);
        EXPECT_EQ(facts->matching_participant_rows, expected_participants);
        EXPECT_EQ(facts->assignment_rows, expected_assignments);
        EXPECT_EQ(facts->matching_assignment_rows, expected_assignments);
    }

    void expect_match_identity(
        const CreateMatchResult &result,
        const CreateMatchRequest &request)
    {
        ASSERT_TRUE(result.match.has_value());
        EXPECT_EQ(result.match->create_request_id, request.create_request_id);
        EXPECT_EQ(result.match->match_id, request.match_id);
        EXPECT_EQ(result.match->first_player_id, request.first_player_id);
        EXPECT_EQ(result.match->second_player_id, request.second_player_id);
    }

    class MatchRepositoryDatabaseTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            config_ = database_config();
            ASSERT_NE(config_.password, nullptr);
            ASSERT_NE(config_.password[0], '\0');

            primary_ = std::make_unique<TestDatabaseConnection>();
            observer_ = std::make_unique<TestDatabaseConnection>();
            ASSERT_TRUE(primary_->connect(config_)) << primary_->error();
            ASSERT_TRUE(observer_->connect(config_)) << observer_->error();
        }

        MYSQL *primary() const noexcept
        {
            return primary_->get();
        }

        MYSQL *observer() const noexcept
        {
            return observer_->get();
        }

        const DatabaseConfig &config() const noexcept
        {
            return config_;
        }

    private:
        DatabaseConfig config_;
        std::unique_ptr<TestDatabaseConnection> primary_;
        std::unique_ptr<TestDatabaseConnection> observer_;
    };

    struct StartGate
    {
        std::mutex mutex;
        std::condition_variable condition;
        std::size_t ready{0};
        bool start{false};
    };

    struct ConcurrentOutcome
    {
        bool called{false};
        CreateMatchResult result;
        std::string setup_error;
    };

    void run_concurrent_creation(
        const DatabaseConfig &config,
        const CreateMatchRequest &request,
        StartGate &gate,
        ConcurrentOutcome &outcome)
    {
        if (mysql_thread_init() != 0)
        {
            outcome.setup_error = "mysql_thread_init failed";

            std::unique_lock<std::mutex> lock(gate.mutex);
            ++gate.ready;
            gate.condition.notify_all();
            gate.condition.wait(lock, [&gate]
            {
                return gate.start;
            });
            return;
        }

        {
            TestDatabaseConnection connection;
            const bool connected = connection.connect(config);

            {
                std::unique_lock<std::mutex> lock(gate.mutex);
                ++gate.ready;
                gate.condition.notify_all();
                gate.condition.wait(lock, [&gate]
                {
                    return gate.start;
                });
            }

            if (!connected)
            {
                outcome.setup_error = connection.error();
            }
            else
            {
                MatchRepository repository(connection.get());
                outcome.result = repository.create_match(request);
                outcome.called = true;
            }
        }

        mysql_thread_end();
    }
}

TEST(MatchRepositoryTest, NullConnection)
{
    MatchRepository repository(nullptr);
    const CreateMatchRequest request{"D12-C-null", "D12-M-null", 101, 202};

    const CreateMatchResult result = repository.create_match(request);

    EXPECT_EQ(result.state, CreateMatchStates::ConnectionError);
    EXPECT_FALSE(result.match.has_value());
}

TEST(MatchRepositoryTest, InvalidRequestsAreRejectedBeforeDatabaseAccess)
{
    MatchRepository repository(nullptr);
    const std::array<CreateMatchRequest, 6> invalid_requests{{
        {"", "D12-M", 1, 2},
        {std::string(65, 'r'), "D12-M", 1, 2},
        {"D12-C", "", 1, 2},
        {"D12-C", std::string(65, 'm'), 1, 2},
        {"D12-C", "D12-M", 0, 2},
        {"D12-C", "D12-M", 7, 7}}};

    for (const CreateMatchRequest &request : invalid_requests)
    {
        const CreateMatchResult result = repository.create_match(request);
        EXPECT_EQ(result.state, CreateMatchStates::InvalidRequest);
        EXPECT_FALSE(result.match.has_value());
    }
}

TEST_F(MatchRepositoryDatabaseTest, SuccessAndReplayPersistExactlyOneAssignment)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest request{
        "D12-C-" + std::to_string(seed),
        "D12-M-" + std::to_string(seed),
        seed,
        seed + 1U};
    MatchRowsCleanup cleanup(
        primary(),
        {request.match_id},
        {request.first_player_id, request.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {request.first_player_id, request.second_player_id})) << mysql_error(primary());

    MatchRepository repository(primary());
    const CreateMatchResult created = repository.create_match(request);

    ASSERT_EQ(created.state, CreateMatchStates::Success) << created.error.message;
    expect_match_identity(created, request);
    expect_facts(observer(), request, 1U, 2U, 2U);

    const CreateMatchResult replayed = repository.create_match(request);

    ASSERT_EQ(replayed.state, CreateMatchStates::Replayed) << replayed.error.message;
    expect_match_identity(replayed, request);
    expect_facts(observer(), request, 1U, 2U, 2U);
}

TEST_F(MatchRepositoryDatabaseTest, ExistingRequestWithDifferentPayloadConflicts)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest original{
        "D12-C-RQ-" + std::to_string(seed),
        "D12-M-RQ-A-" + std::to_string(seed),
        seed,
        seed + 1U};
    const CreateMatchRequest conflicting{
        original.create_request_id,
        "D12-M-RQ-B-" + std::to_string(seed),
        original.first_player_id,
        original.second_player_id};
    MatchRowsCleanup cleanup(
        primary(),
        {original.match_id, conflicting.match_id},
        {original.first_player_id, original.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {original.first_player_id, original.second_player_id})) << mysql_error(primary());

    MatchRepository repository(primary());
    ASSERT_EQ(repository.create_match(original).state, CreateMatchStates::Success);

    const CreateMatchResult result = repository.create_match(conflicting);

    EXPECT_EQ(result.state, CreateMatchStates::RequestConflict);
    EXPECT_FALSE(result.match.has_value());
    expect_facts(observer(), original, 1U, 2U, 2U);
    expect_facts(observer(), conflicting, 0U, 0U, 0U);
}

TEST_F(MatchRepositoryDatabaseTest, ExistingMatchWithDifferentRequestConflicts)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest original{
        "D12-C-MC-A-" + std::to_string(seed),
        "D12-M-MC-" + std::to_string(seed),
        seed,
        seed + 1U};
    const CreateMatchRequest conflicting{
        "D12-C-MC-B-" + std::to_string(seed),
        original.match_id,
        seed + 2U,
        seed + 3U};
    MatchRowsCleanup cleanup(
        primary(),
        {original.match_id},
        {original.first_player_id,
         original.second_player_id,
         conflicting.first_player_id,
         conflicting.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {original.first_player_id,
        original.second_player_id,
        conflicting.first_player_id,
        conflicting.second_player_id})) << mysql_error(primary());

    MatchRepository repository(primary());
    ASSERT_EQ(repository.create_match(original).state, CreateMatchStates::Success);

    const CreateMatchResult result = repository.create_match(conflicting);

    EXPECT_EQ(result.state, CreateMatchStates::MatchConflict);
    EXPECT_FALSE(result.match.has_value());
    expect_facts(observer(), original, 1U, 2U, 2U);
}

TEST_F(MatchRepositoryDatabaseTest, MissingPlayerRollsBackEveryMatchRow)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest request{
        "D12-C-MISSING-" + std::to_string(seed),
        "D12-M-MISSING-" + std::to_string(seed),
        seed,
        seed + 1U};
    MatchRowsCleanup cleanup(
        primary(),
        {request.match_id},
        {request.first_player_id, request.second_player_id});
    ASSERT_TRUE(insert_players(primary(), {request.first_player_id}))
        << mysql_error(primary());

    MatchRepository repository(primary());
    const CreateMatchResult result = repository.create_match(request);

    EXPECT_EQ(result.state, CreateMatchStates::PlayerNotFound);
    EXPECT_FALSE(result.match.has_value());
    expect_facts(observer(), request, 0U, 0U, 0U);
}

TEST_F(MatchRepositoryDatabaseTest, ActivePlayerRejectsNewMatchWithoutDamagingOriginal)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest original{
        "D12-C-ACTIVE-A-" + std::to_string(seed),
        "D12-M-ACTIVE-A-" + std::to_string(seed),
        seed,
        seed + 1U};
    const CreateMatchRequest attempted{
        "D12-C-ACTIVE-B-" + std::to_string(seed),
        "D12-M-ACTIVE-B-" + std::to_string(seed),
        original.first_player_id,
        seed + 2U};
    MatchRowsCleanup cleanup(
        primary(),
        {original.match_id, attempted.match_id},
        {original.first_player_id,
         original.second_player_id,
         attempted.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {original.first_player_id,
        original.second_player_id,
        attempted.second_player_id})) << mysql_error(primary());
    ASSERT_TRUE(insert_persisted_match(primary(), original)) << mysql_error(primary());

    MatchRepository repository(primary());
    const CreateMatchResult result = repository.create_match(attempted);

    EXPECT_EQ(result.state, CreateMatchStates::PlayerAlreadyAssigned);
    EXPECT_FALSE(result.match.has_value());
    expect_facts(observer(), original, 1U, 2U, 2U);
    expect_facts(observer(), attempted, 0U, 0U, 0U);
}

TEST_F(MatchRepositoryDatabaseTest, CorruptStoredCreationIsReportedAsDataError)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest request{
        "D12-C-CORRUPT-" + std::to_string(seed),
        "D12-M-CORRUPT-" + std::to_string(seed),
        seed,
        seed + 1U};
    MatchRowsCleanup cleanup(
        primary(),
        {request.match_id},
        {request.first_player_id, request.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {request.first_player_id, request.second_player_id})) << mysql_error(primary());
    ASSERT_TRUE(insert_persisted_match(primary(), request, false, false))
        << mysql_error(primary());

    MatchRepository repository(primary());
    const CreateMatchResult result = repository.create_match(request);

    EXPECT_EQ(result.state, CreateMatchStates::DataError);
    EXPECT_FALSE(result.match.has_value());

    const auto facts = read_persisted_facts(observer(), request);
    ASSERT_TRUE(facts.has_value()) << mysql_error(observer());
    EXPECT_EQ(facts->matching_match_rows, 1U);
    EXPECT_EQ(facts->participant_rows, 1U);
    EXPECT_EQ(facts->assignment_rows, 0U);
}

TEST_F(MatchRepositoryDatabaseTest, EveryPreCommitFaultRollsBackAndAllowsRetry)
{
    const std::array<CreateMatchFaultPoint, 4> fault_points{{
            CreateMatchFaultPoint::AfterMatchInsert,
            CreateMatchFaultPoint::AfterFirstParticipantInsert,
            CreateMatchFaultPoint::AfterFirstAssignmentInsert,
            CreateMatchFaultPoint::BeforeCommit}};

    for (std::size_t index = 0; index < fault_points.size(); ++index)
    {
        SCOPED_TRACE(index);
        const std::uint64_t seed = next_seed();
        const CreateMatchRequest request{
            "D12-C-FAULT-" + std::to_string(seed),
            "D12-M-FAULT-" + std::to_string(seed),
            seed,
            seed + 1U};
        MatchRowsCleanup cleanup(
            primary(),
            {request.match_id},
            {request.first_player_id, request.second_player_id});
        ASSERT_TRUE(insert_players(
            primary(),
            {request.first_player_id, request.second_player_id})) << mysql_error(primary());

        MatchRepository repository(primary());
        const CreateMatchResult failed =
            repository.create_match(request, fault_points[index]);

        EXPECT_EQ(failed.state, CreateMatchStates::SqlError);
        EXPECT_FALSE(failed.match.has_value());
        expect_facts(observer(), request, 0U, 0U, 0U);

        const CreateMatchResult retried = repository.create_match(request);
        ASSERT_EQ(retried.state, CreateMatchStates::Success)
            << retried.error.message;
        expect_match_identity(retried, request);
        expect_facts(observer(), request, 1U, 2U, 2U);
    }
}

TEST_F(MatchRepositoryDatabaseTest, CommitAcknowledgementLossPersistsAndReplays)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest request{
        "D12-C-ACK-" + std::to_string(seed),
        "D12-M-ACK-" + std::to_string(seed),
        seed,
        seed + 1U};
    MatchRowsCleanup cleanup(
        primary(),
        {request.match_id},
        {request.first_player_id, request.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {request.first_player_id, request.second_player_id})) << mysql_error(primary());

    MatchRepository repository(primary());
    const CreateMatchResult unknown =
        repository.create_match(request, CreateMatchFaultPoint::CommitAckLost);

    EXPECT_EQ(unknown.state, CreateMatchStates::CommitOutcomeUnknown);
    EXPECT_FALSE(unknown.match.has_value());
    EXPECT_EQ(unknown.error.code, static_cast<unsigned int>(CR_SERVER_LOST));
    expect_facts(observer(), request, 1U, 2U, 2U);

    const CreateMatchResult replayed = repository.create_match(request);

    ASSERT_EQ(replayed.state, CreateMatchStates::Replayed)
        << replayed.error.message;
    expect_match_identity(replayed, request);
    expect_facts(observer(), request, 1U, 2U, 2U);
}

TEST_F(MatchRepositoryDatabaseTest, ConcurrentOverlappingPairsCreateOnlyOneMatch)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest first{
        "D12-C-CON-A-" + std::to_string(seed),
        "D12-M-CON-A-" + std::to_string(seed),
        seed,
        seed + 1U};
    const CreateMatchRequest second{
        "D12-C-CON-B-" + std::to_string(seed),
        "D12-M-CON-B-" + std::to_string(seed),
        seed + 1U,
        seed + 2U};
    MatchRowsCleanup cleanup(
        primary(),
        {first.match_id, second.match_id},
        {first.first_player_id, first.second_player_id, second.second_player_id});
    ASSERT_TRUE(insert_players(
        primary(),
        {first.first_player_id, first.second_player_id, second.second_player_id}))
        << mysql_error(primary());

    StartGate gate;
    ConcurrentOutcome first_outcome;
    ConcurrentOutcome second_outcome;
    std::thread first_thread(
        run_concurrent_creation,
        std::cref(config()),
        std::cref(first),
        std::ref(gate),
        std::ref(first_outcome));
    std::thread second_thread(
        run_concurrent_creation,
        std::cref(config()),
        std::cref(second),
        std::ref(gate),
        std::ref(second_outcome));

    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        gate.condition.wait(lock, [&gate]
        {
            return gate.ready == 2U;
        });
        gate.start = true;
    }
    gate.condition.notify_all();

    first_thread.join();
    second_thread.join();

    ASSERT_TRUE(first_outcome.called) << first_outcome.setup_error;
    ASSERT_TRUE(second_outcome.called) << second_outcome.setup_error;

    const std::array<CreateMatchStates, 2> states{{
            first_outcome.result.state,
            second_outcome.result.state}};
    std::size_t success_count = 0;
    std::size_t player_assigned_count = 0;
    std::size_t retryable_count = 0;
    for (const CreateMatchStates state : states)
    {
        success_count += state == CreateMatchStates::Success ? 1U : 0U;
        player_assigned_count += state == CreateMatchStates::PlayerAlreadyAssigned ? 1U : 0U;
        retryable_count += state == CreateMatchStates::RetryableError ? 1U : 0U;
    }

    EXPECT_EQ(success_count, 1U);
    EXPECT_EQ(player_assigned_count + retryable_count, 1U);

    if (first_outcome.result.state == CreateMatchStates::RetryableError ||
        second_outcome.result.state == CreateMatchStates::RetryableError)
    {
        const CreateMatchRequest &retry_request =
            first_outcome.result.state == CreateMatchStates::RetryableError
            ? first
            : second;
        MatchRepository repository(primary());
        const CreateMatchResult retry = repository.create_match(retry_request);
        EXPECT_EQ(retry.state, CreateMatchStates::PlayerAlreadyAssigned)
            << retry.error.message;
        EXPECT_FALSE(retry.match.has_value());
    }

    const std::string count_matches_sql =
        "SELECT COUNT(*) FROM matches WHERE match_id IN ('" +
        first.match_id + "', '" + second.match_id + "')";
    const auto match_count = read_unsigned_scalar(observer(), count_matches_sql);
    ASSERT_TRUE(match_count.has_value()) << mysql_error(observer());
    EXPECT_EQ(*match_count, 1U);

    const std::string shared_assignment_sql =
        "SELECT COUNT(*) FROM active_assignments WHERE player_id = " +
        std::to_string(first.second_player_id);
    const auto shared_assignment_count =
        read_unsigned_scalar(observer(), shared_assignment_sql);
    ASSERT_TRUE(shared_assignment_count.has_value()) << mysql_error(observer());
    EXPECT_EQ(*shared_assignment_count, 1U);
}

TEST_F(MatchRepositoryDatabaseTest, PendingAssignmentRejectsCompletedMatchWithActiveRows)
{
    const std::uint64_t seed = next_seed();
    const CreateMatchRequest request{"D13-C-" + std::to_string(seed), "D13-M-" + std::to_string(seed), seed, seed + 1U};
    MatchRowsCleanup cleanup(primary(), {request.match_id}, {request.first_player_id, request.second_player_id});
    ASSERT_TRUE(insert_players(primary(), {request.first_player_id, request.second_player_id})) << mysql_error(primary());
    MatchRepository repository(primary());
    ASSERT_EQ(repository.create_match(request).state, CreateMatchStates::Success);
    ASSERT_EQ(repository.get_pending_assignment(request.first_player_id).state, GetPendingAssignmentStates::Found);
    ASSERT_TRUE(execute_sql(primary(), "UPDATE matches SET state = 1, completed_at = CURRENT_TIMESTAMP(6) WHERE match_id = '" +
        request.match_id + "'")) << mysql_error(primary());
    const GetPendingAssignmentResult result = repository.get_pending_assignment(request.first_player_id);
    EXPECT_EQ(result.state, GetPendingAssignmentStates::DataError);
    EXPECT_FALSE(result.assignment.has_value());
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    if (mysql_library_init(0, nullptr, nullptr) != 0)
    {
        return 2;
    }

    const int result = RUN_ALL_TESTS();
    mysql_library_end();
    return result;
}

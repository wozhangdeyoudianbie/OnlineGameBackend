#include "match_repository.h"
#include "mysql_RAII.h"
#include <mysql.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <string>

namespace
{
    constexpr const char *kStartTransactionSql = "START TRANSACTION";
    constexpr const char *kLockPlayerSql =
        "SELECT player_id "
        "FROM players "
        "WHERE player_id = ? "
        "FOR UPDATE";
    constexpr const char *kFindCreationForUpdateSql =
        "SELECT m.match_id, mp.player_id "
        "FROM matches AS m "
        "LEFT JOIN match_players AS mp "
        "ON mp.match_id = m.match_id "
        "WHERE m.create_request_id = ? "
        "ORDER BY mp.player_id "
        "FOR UPDATE";
    constexpr const char *kFindMatchForUpdateSql =
        "SELECT create_request_id "
        "FROM matches "
        "WHERE match_id = ? "
        "FOR UPDATE";
    constexpr const char *kFindActiveAssignmentsForUpdateSql =
        "SELECT player_id, match_id "
        "FROM active_assignments "
        "WHERE player_id IN (?, ?) "
        "ORDER BY player_id "
        "FOR UPDATE";
    constexpr const char *kInsertMatchSql =
        "INSERT INTO matches "
        "(match_id, create_request_id, state) "
        "VALUES (?, ?, 0)";
    constexpr const char *kInsertMatchPlayerSql =
        "INSERT INTO match_players "
        "(match_id, player_id) "
        "VALUES (?, ?)";
    constexpr const char *kInsertActiveAssignmentSql =
        "INSERT INTO active_assignments "
        "(match_id, player_id) "
        "VALUES (?, ?)";
    constexpr const char *kFindPendingAssignmentSql =
        "SELECT m.create_request_id, a.match_id, "
        "CASE WHEN m.state = 0 THEN mp.player_id END "
        "FROM active_assignments AS a "
        "JOIN matches AS m ON m.match_id = a.match_id "
        "LEFT JOIN match_players AS mp "
        "ON mp.match_id = a.match_id AND mp.player_id <> a.player_id "
        "WHERE a.player_id = ? "
        "LIMIT 2";
    constexpr unsigned int kLockWaitTimeoutError = 1205;
    constexpr unsigned int kDeadlockError = 1213;
    constexpr unsigned int kDuplicateEntryError = 1062;

    // 判断错误码是否表示连接断开。
    bool is_disconnect_error(unsigned int error_code) noexcept
    {
        return error_code == CR_SERVER_GONE_ERROR || error_code == CR_SERVER_LOST;
    }

    // 唯一约束竞争失败后，回滚并沿用相同身份重试，由查询阶段判定冲突类型。
    bool is_retryable_error(unsigned int error_code) noexcept
    {
        return error_code == kLockWaitTimeoutError ||
            error_code == kDeadlockError ||
            error_code == kDuplicateEntryError;
    }

    // 将 MySQL 错误码转换为创建比赛的错误状态。
    CreateMatchStates classify_sql_error(unsigned int error_code) noexcept
    {
        if (is_disconnect_error(error_code))
        {
            return CreateMatchStates::ConnectionError;
        }
        if (is_retryable_error(error_code))
        {
            return CreateMatchStates::RetryableError;
        }
        return CreateMatchStates::SqlError;
    }

    // 保存事务内单个步骤的执行状态和错误信息。
    struct StepResult
    {
        CreateMatchStates state{CreateMatchStates::Success};
        CreateMatchError error;

        // 判断本步骤是否成功。
        bool ok() const noexcept
        {
            return state == CreateMatchStates::Success;
        }
    };

    struct StoredCreation
    {
        std::string match_id;
        std::array<std::uint64_t, 2> player_ids{};
    };

    struct CreationLookupResult
    {
        StepResult step;
        std::optional<StoredCreation> creation;
    };

    struct MatchLookupResult
    {
        StepResult step;
        std::optional<std::string> create_request_id;
    };

    // 提取连接错误，保留错误码与 MySQL 原始诊断信息。
    StepResult connection_failure(MYSQL *connection)
    {
        const unsigned int error_code = mysql_errno(connection);
        return {classify_sql_error(error_code), {error_code, std::string("MySQL 连接操作失败：") + mysql_error(connection)}};
    }

    // 提取预处理语句错误，保留错误码与 MySQL 原始诊断信息。
    StepResult statement_failure(MYSQL_STMT *statement)
    {
        const unsigned int error_code = mysql_stmt_errno(statement);
        return {classify_sql_error(error_code), {error_code, std::string("MySQL 预处理语句执行失败：") + mysql_stmt_error(statement)}};
    }

    // 绑定文本参数；字符串和长度变量必须存活到语句执行结束。
    void bind_text(MYSQL_BIND &bind, std::string &value, unsigned long &length)
    {
        length = static_cast<unsigned long>(value.size());
        bind.buffer_type = MYSQL_TYPE_STRING;
        bind.buffer = value.data();
        bind.buffer_length = length;
        bind.length = &length;
    }

    // 绑定无符号整数参数，避免玩家 ID 被按有符号数解释。
    void bind_unsigned_long_long(MYSQL_BIND &bind, unsigned long long &value)
    {
        bind.buffer_type = MYSQL_TYPE_LONGLONG;
        bind.buffer = &value;
        bind.is_unsigned = true;
    }

    // 按创建请求锁定已存比赛及参与者；不存在时返回 Success + nullopt。
    CreationLookupResult find_creation_for_update(MYSQL *connection, const std::string &create_request_id)
    {
        MYSQL_STMT *new_statement = mysql_stmt_init(connection);
        if (new_statement == nullptr)
        {
            return {connection_failure(connection), std::nullopt};
        }
        MysqlStatement statement(new_statement);
        if (mysql_stmt_prepare(statement.get(), kFindCreationForUpdateSql, static_cast<unsigned long>(std::strlen(kFindCreationForUpdateSql))) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        std::string bound_create_request_id = create_request_id;
        unsigned long create_request_id_length = 0;
        MYSQL_BIND parameter_bind[1]{};
        bind_text(parameter_bind[0], bound_create_request_id, create_request_id_length);
        if (mysql_stmt_bind_param(statement.get(), parameter_bind) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        if (mysql_stmt_execute(statement.get()) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        MysqlStatementResult result(statement.get());
        std::array<char, 64> match_id_buffer{};
        unsigned long match_id_length = 0;
        unsigned long long player_id = 0;
        bool match_id_is_null = false;
        bool player_id_is_null = false;
        bool match_id_error = false;
        bool player_id_error = false;
        MYSQL_BIND result_bind[2]{};
        result_bind[0].buffer_type = MYSQL_TYPE_STRING;
        result_bind[0].buffer = match_id_buffer.data();
        result_bind[0].buffer_length = static_cast<unsigned long>(match_id_buffer.size());
        result_bind[0].length = &match_id_length;
        result_bind[0].is_null = &match_id_is_null;
        result_bind[0].error = &match_id_error;
        bind_unsigned_long_long(result_bind[1], player_id);
        result_bind[1].is_null = &player_id_is_null;
        result_bind[1].error = &player_id_error;
        if (mysql_stmt_bind_result(statement.get(), result_bind) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        StoredCreation stored;
        std::size_t player_count = 0;
        while (true)
        {
            match_id_length = 0;
            player_id = 0;
            match_id_is_null = false;
            player_id_is_null = false;
            match_id_error = false;
            player_id_error = false;
            const int fetch_state = mysql_stmt_fetch(statement.get());
            if (fetch_state == MYSQL_NO_DATA)
            {
                if (player_count == 0)
                {
                    return {{}, std::nullopt};
                }
                break;
            }
            if (fetch_state == MYSQL_DATA_TRUNCATED)
            {
                return {{CreateMatchStates::DataError, {0, "创建记录字段被截断"}}, std::nullopt};
            }
            if (fetch_state != 0)
            {
                return {statement_failure(statement.get()), std::nullopt};
            }
            if (match_id_is_null || match_id_error || match_id_length == 0 || match_id_length > match_id_buffer.size() || player_id_is_null || player_id_error || player_id == 0)
            {
                return {{CreateMatchStates::DataError, {0, "创建记录字段无效"}}, std::nullopt};
            }
            const std::string row_match_id(match_id_buffer.data(), static_cast<std::size_t>(match_id_length));
            if (player_count == 0)
            {
                stored.match_id = row_match_id;
            }
            else if (row_match_id != stored.match_id)
            {
                return {{CreateMatchStates::DataError, {0, "同一创建请求对应了不同比赛"}}, std::nullopt};
            }
            if (player_count >= stored.player_ids.size())
            {
                return {{CreateMatchStates::DataError, {0, "创建记录的玩家数量不是两名"}}, std::nullopt};
            }
            const std::uint64_t current_player_id = static_cast<std::uint64_t>(player_id);
            if (player_count != 0 && current_player_id == stored.player_ids[0])
            {
                return {{CreateMatchStates::DataError, {0, "创建记录包含重复玩家"}}, std::nullopt};
            }
            stored.player_ids[player_count] = current_player_id;
            ++player_count;
        }
        if (player_count != stored.player_ids.size())
        {
            return {{CreateMatchStates::DataError, {0, "创建记录的玩家数量不是两名"}}, std::nullopt};
        }
        return {{}, stored};
    }

    // 按比赛 ID 锁定记录并读取创建请求 ID；不存在时返回 Success + nullopt。
    MatchLookupResult find_match_for_update(MYSQL *connection, const std::string &match_id)
    {
        MYSQL_STMT *new_statement = mysql_stmt_init(connection);
        if (new_statement == nullptr)
        {
            return {connection_failure(connection), std::nullopt};
        }
        MysqlStatement statement(new_statement);
        if (mysql_stmt_prepare(statement.get(), kFindMatchForUpdateSql, static_cast<unsigned long>(std::strlen(kFindMatchForUpdateSql))) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        std::string bound_match_id = match_id;
        unsigned long match_id_length = 0;
        MYSQL_BIND parameter_bind[1]{};
        bind_text(parameter_bind[0], bound_match_id, match_id_length);
        if (mysql_stmt_bind_param(statement.get(), parameter_bind) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        if (mysql_stmt_execute(statement.get()) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        MysqlStatementResult result(statement.get());
        std::array<char, 64> create_request_id_buffer{};
        unsigned long create_request_id_length = 0;
        bool create_request_id_is_null = false;
        bool create_request_id_error = false;
        MYSQL_BIND result_bind[1]{};
        result_bind[0].buffer_type = MYSQL_TYPE_STRING;
        result_bind[0].buffer = create_request_id_buffer.data();
        result_bind[0].buffer_length = static_cast<unsigned long>(create_request_id_buffer.size());
        result_bind[0].length = &create_request_id_length;
        result_bind[0].is_null = &create_request_id_is_null;
        result_bind[0].error = &create_request_id_error;
        if (mysql_stmt_bind_result(statement.get(), result_bind) != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        const int fetch_state = mysql_stmt_fetch(statement.get());
        if (fetch_state == MYSQL_NO_DATA)
        {
            return {{}, std::nullopt};
        }
        if (fetch_state == MYSQL_DATA_TRUNCATED)
        {
            return {{CreateMatchStates::DataError, {0, "创建请求 ID 被截断"}}, std::nullopt};
        }
        if (fetch_state != 0)
        {
            return {statement_failure(statement.get()), std::nullopt};
        }
        if (create_request_id_is_null || create_request_id_error || create_request_id_length == 0 ||
            create_request_id_length > create_request_id_buffer.size())
        {
            return {{CreateMatchStates::DataError, {0, "创建请求 ID 无效"}}, std::nullopt};
        }
        return {{}, std::string(create_request_id_buffer.data(), static_cast<std::size_t>(create_request_id_length))};
    }

    // 查询并锁定一名玩家；不存在与结果数据异常分别归类。
    StepResult lock_player_for_update(MYSQL *connection, std::uint64_t player_id)
    {
        if (player_id == 0)
        {
            return {CreateMatchStates::DataError, {0, "玩家 ID 不能为 0"}};
        }
        MYSQL_STMT *new_statement = mysql_stmt_init(connection);
        if (new_statement == nullptr)
        {
            return connection_failure(connection);
        }
        MysqlStatement statement(new_statement);
        if (mysql_stmt_prepare(statement.get(), kLockPlayerSql, static_cast<unsigned long>(std::strlen(kLockPlayerSql))) != 0)
        {
            return statement_failure(statement.get());
        }
        unsigned long long bound_player_id = static_cast<unsigned long long>(player_id);
        MYSQL_BIND parameter_bind[1]{};
        bind_unsigned_long_long(parameter_bind[0], bound_player_id);
        if (mysql_stmt_bind_param(statement.get(), parameter_bind) != 0)
        {
            return statement_failure(statement.get());
        }
        if (mysql_stmt_execute(statement.get()) != 0)
        {
            return statement_failure(statement.get());
        }
        MysqlStatementResult result(statement.get());
        unsigned long long locked_player_id = 0;
        bool player_id_is_null = false;
        bool player_id_error = false;
        MYSQL_BIND result_bind[1]{};
        bind_unsigned_long_long(result_bind[0], locked_player_id);
        result_bind[0].is_null = &player_id_is_null;
        result_bind[0].error = &player_id_error;
        if (mysql_stmt_bind_result(statement.get(), result_bind) != 0)
        {
            return statement_failure(statement.get());
        }
        const int fetch_state = mysql_stmt_fetch(statement.get());
        if (fetch_state == MYSQL_NO_DATA)
        {
            return {CreateMatchStates::PlayerNotFound, {0, "玩家不存在"}};
        }
        if (fetch_state == MYSQL_DATA_TRUNCATED)
        {
            return {CreateMatchStates::DataError, {0, "查询到的玩家 ID 被截断"}};
        }
        if (fetch_state != 0)
        {
            return statement_failure(statement.get());
        }
        if (player_id_is_null || player_id_error || locked_player_id == 0 || locked_player_id != bound_player_id)
        {
            return {CreateMatchStates::DataError, {0, "查询到的玩家 ID 无效或与请求不一致"}};
        }
        return {};
    }

    // 按玩家 ID 从小到大的固定顺序加锁，第一步失败时立即返回。
    StepResult lock_players_in_order(MYSQL *connection, std::uint64_t first_player_id, std::uint64_t second_player_id)
    {
        if (first_player_id == 0 || second_player_id == 0 || first_player_id == second_player_id)
        {
            return {CreateMatchStates::DataError, {0, "玩家 ID 必须非 0 且互不相同"}};
        }
        const std::uint64_t first = std::min(first_player_id, second_player_id);
        const std::uint64_t second = std::max(first_player_id, second_player_id);
        StepResult step = lock_player_for_update(connection, first);
        if (!step.ok())
        {
            return step;
        }
        return lock_player_for_update(connection, second);
    }

    // 检查两名玩家是否已有活动分配；调用方须已在当前事务中锁定两名玩家。
    StepResult require_no_active_assignments(MYSQL *connection, std::uint64_t first_player_id, std::uint64_t second_player_id)
    {
        MYSQL_STMT *new_statement = mysql_stmt_init(connection);
        if (new_statement == nullptr)
        {
            return connection_failure(connection);
        }
        MysqlStatement statement(new_statement);
        if (mysql_stmt_prepare(statement.get(), kFindActiveAssignmentsForUpdateSql, static_cast<unsigned long>(std::strlen(kFindActiveAssignmentsForUpdateSql))) != 0)
        {
            return statement_failure(statement.get());
        }
        unsigned long long bound_first_player_id = static_cast<unsigned long long>(first_player_id);
        unsigned long long bound_second_player_id = static_cast<unsigned long long>(second_player_id);
        MYSQL_BIND parameter_bind[2]{};
        bind_unsigned_long_long(parameter_bind[0], bound_first_player_id);
        bind_unsigned_long_long(parameter_bind[1], bound_second_player_id);
        if (mysql_stmt_bind_param(statement.get(), parameter_bind) != 0)
        {
            return statement_failure(statement.get());
        }
        if (mysql_stmt_execute(statement.get()) != 0)
        {
            return statement_failure(statement.get());
        }
        MysqlStatementResult result(statement.get());
        unsigned long long player_id = 0;
        bool player_id_is_null = false;
        bool player_id_error = false;
        std::array<char, 64> match_id_buffer{};
        unsigned long match_id_length = 0;
        bool match_id_is_null = false;
        bool match_id_error = false;
        MYSQL_BIND result_bind[2]{};
        bind_unsigned_long_long(result_bind[0], player_id);
        result_bind[0].is_null = &player_id_is_null;
        result_bind[0].error = &player_id_error;
        result_bind[1].buffer_type = MYSQL_TYPE_STRING;
        result_bind[1].buffer = match_id_buffer.data();
        result_bind[1].buffer_length = static_cast<unsigned long>(match_id_buffer.size());
        result_bind[1].length = &match_id_length;
        result_bind[1].is_null = &match_id_is_null;
        result_bind[1].error = &match_id_error;
        if (mysql_stmt_bind_result(statement.get(), result_bind) != 0)
        {
            return statement_failure(statement.get());
        }
        const int fetch_state = mysql_stmt_fetch(statement.get());
        if (fetch_state == MYSQL_NO_DATA)
        {
            return {};
        }
        if (fetch_state == MYSQL_DATA_TRUNCATED)
        {
            return {CreateMatchStates::DataError, {0, "活动分配字段被截断"}};
        }
        if (fetch_state != 0)
        {
            return statement_failure(statement.get());
        }
        if (player_id_is_null || player_id_error || player_id == 0 ||
            (player_id != bound_first_player_id && player_id != bound_second_player_id))
        {
            return {CreateMatchStates::DataError, {0, "活动分配的玩家 ID 无效或与请求不一致"}};
        }
        if (match_id_is_null || match_id_error || match_id_length == 0 || match_id_length > match_id_buffer.size())
        {
            return {CreateMatchStates::DataError, {0, "活动分配的比赛 ID 无效"}};
        }
        return {CreateMatchStates::PlayerAlreadyAssigned, {0, "玩家已有活动分配"}};
    }

    // 预处理、绑定并执行一条写语句，并校验影响行数是否等于预期。
    StepResult execute_command(MYSQL *connection, const char *sql, MYSQL_BIND *parameters, my_ulonglong expected_affected_rows)
    {
        MYSQL_STMT *new_statement = mysql_stmt_init(connection);
        if (new_statement == nullptr)
        {
            return connection_failure(connection);
        }

        MysqlStatement statement(new_statement);
        if (mysql_stmt_prepare(statement.get(), sql, static_cast<unsigned long>(std::strlen(sql))) != 0)
        {
            return statement_failure(statement.get());
        }
        if (mysql_stmt_bind_param(statement.get(), parameters) != 0)
        {
            return statement_failure(statement.get());
        }
        if (mysql_stmt_execute(statement.get()) != 0)
        {
            return statement_failure(statement.get());
        }
        const my_ulonglong affected_rows = mysql_stmt_affected_rows(statement.get());
        if (affected_rows != expected_affected_rows)
        {
            return {CreateMatchStates::DataError, {0, "受影响行数异常：预期 " + std::to_string(expected_affected_rows) + "，实际 " + std::to_string(affected_rows)}};
        }
        return {};
    }

    // 写入比赛及其创建请求 ID，初始状态为未完成。
    StepResult insert_match(MYSQL *connection, const CreateMatchRequest &request)
    {
        std::string bound_match_id = request.match_id;
        std::string bound_create_request_id = request.create_request_id;
        unsigned long match_id_length = 0;
        unsigned long create_request_id_length = 0;
        MYSQL_BIND parameters[2]{};
        bind_text(parameters[0], bound_match_id, match_id_length);
        bind_text(parameters[1], bound_create_request_id, create_request_id_length);
        return execute_command(connection, kInsertMatchSql, parameters, 1);
    }

    // 把一名玩家写入本场比赛的参与者记录。
    StepResult insert_match_player(MYSQL *connection, const std::string &match_id, std::uint64_t player_id)
    {
        std::string bound_match_id = match_id;
        unsigned long match_id_length = 0;
        unsigned long long bound_player_id = static_cast<unsigned long long>(player_id);
        MYSQL_BIND parameters[2]{};
        bind_text(parameters[0], bound_match_id, match_id_length);
        bind_unsigned_long_long(parameters[1], bound_player_id);
        return execute_command(connection, kInsertMatchPlayerSql, parameters, 1);
    }

    // 为一名玩家写入本场比赛的活动分配。
    StepResult insert_active_assignment(MYSQL *connection, const std::string &match_id, std::uint64_t player_id)
    {
        std::string bound_match_id = match_id;
        unsigned long match_id_length = 0;
        unsigned long long bound_player_id = static_cast<unsigned long long>(player_id);
        MYSQL_BIND parameters[2]{};
        bind_text(parameters[0], bound_match_id, match_id_length);
        bind_unsigned_long_long(parameters[1], bound_player_id);
        return execute_command(connection, kInsertActiveAssignmentSql, parameters, 1);
    }

    // 校验请求：创建请求 ID 和比赛 ID 非空且各不超过 64 字节，双方玩家 ID 均非 0 且互不相同。
    bool is_valid_request(const CreateMatchRequest &request) noexcept
    {
        return !request.create_request_id.empty() && request.create_request_id.size() <= 64 &&
            !request.match_id.empty() && request.match_id.size() <= 64 &&
            request.first_player_id != 0 && request.second_player_id != 0 &&
            request.first_player_id != request.second_player_id;
    }

    // 比较比赛 ID 和两名参与者；参与者顺序不影响幂等重放。
    bool same_creation_payload(const StoredCreation &stored, const CreateMatchRequest &request) noexcept
    {
        return stored.match_id == request.match_id &&
            stored.player_ids[0] == std::min(request.first_player_id, request.second_player_id) &&
            stored.player_ids[1] == std::max(request.first_player_id, request.second_player_id);
    }

    // 按请求中的玩家顺序构造供调用方使用的比赛结果。
    CreatedMatch make_created_match(const CreateMatchRequest &request)
    {
        return {request.create_request_id, request.match_id, request.first_player_id, request.second_player_id};
    }

    // 保护已经开启的事务；未显式结束时在析构中尝试回滚。
    class TransactionGuard final
    {
    public:
        // 事务开启后登记连接，由守卫负责事务收尾。
        explicit TransactionGuard(MYSQL *connection) noexcept : connection_(connection)
        {
        }
        // 事务仍活跃时尝试回滚，避免把未结束的事务留给调用方。
        ~TransactionGuard() noexcept
        {
            if (active_)
            {
                mysql_rollback(connection_);
            }
        }
        // 独占事务的回滚责任，禁止拷贝守卫。
        TransactionGuard(const TransactionGuard &) = delete;
        TransactionGuard &operator=(const TransactionGuard &) = delete;
        // 主动回滚并解除析构责任；事务已结束时直接返回成功。
        bool rollback() noexcept
        {
            if (!active_)
            {
                return true;
            }
            active_ = false;
            return mysql_rollback(connection_) == 0;
        }
        // 提交前解除析构回滚责任；提交失败或确认丢失时返回诊断信息。
        StepResult commit(CreateMatchFaultPoint fault_point)
        {
            active_ = false;
            if (mysql_commit(connection_) != 0)
            {
                return connection_failure(connection_);
            }
            if (fault_point == CreateMatchFaultPoint::CommitAckLost)
            {
                return {CreateMatchStates::ConnectionError, {CR_SERVER_LOST, "故障注入：提交确认丢失"}};
            }
            return {};
        }
    private:
        MYSQL *connection_;
        bool active_{true};
    };

    // 回滚后返回原结果；回滚失败时优先保留已有的连接错误。
    CreateMatchResult rollback_and_return(TransactionGuard &transaction, MYSQL *connection, CreateMatchResult result)
    {
        if (transaction.rollback() || result.state == CreateMatchStates::ConnectionError)
        {
            return result;
        }
        const StepResult rollback_failure = connection_failure(connection);
        return {rollback_failure.state, std::nullopt, rollback_failure.error};
    }
}

// 只保存连接指针，不接管连接所有权。
MatchRepository::MatchRepository(MYSQL *connection) noexcept : connection_(connection)
{
}

// 在同一事务中写入比赛、参与者及活动分配；相同请求可幂等重放。
CreateMatchResult MatchRepository::create_match(const CreateMatchRequest &request, CreateMatchFaultPoint fault_point)
{
    if (!is_valid_request(request))
    {
        return {CreateMatchStates::InvalidRequest, std::nullopt, {}};
    }
    if (connection_ == nullptr)
    {
        return {CreateMatchStates::ConnectionError, std::nullopt, {}};
    }
    if (mysql_query(connection_, kStartTransactionSql) != 0)
    {
        const StepResult failure = connection_failure(connection_);
        return {failure.state, std::nullopt, failure.error};
    }
    TransactionGuard transaction(connection_);
    const CreationLookupResult first_creation = find_creation_for_update(connection_, request.create_request_id);
    if (!first_creation.step.ok())
    {
        return rollback_and_return(transaction, connection_, {first_creation.step.state, std::nullopt, first_creation.step.error});
    }
    if (first_creation.creation)
    {
        if (same_creation_payload(*first_creation.creation, request))
        {
            return rollback_and_return(transaction, connection_, {CreateMatchStates::Replayed, make_created_match(request), {}});
        }
        return rollback_and_return(transaction, connection_, {CreateMatchStates::RequestConflict, std::nullopt, {}});
    }
    StepResult step = lock_players_in_order(connection_, request.first_player_id, request.second_player_id);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    const CreationLookupResult second_creation = find_creation_for_update(connection_, request.create_request_id);
    if (!second_creation.step.ok())
    {
        return rollback_and_return(transaction, connection_, {second_creation.step.state, std::nullopt, second_creation.step.error});
    }
    if (second_creation.creation)
    {
        if (same_creation_payload(*second_creation.creation, request))
        {
            return rollback_and_return(transaction, connection_, {CreateMatchStates::Replayed, make_created_match(request), {}});
        }
        return rollback_and_return(transaction, connection_, {CreateMatchStates::RequestConflict, std::nullopt, {}});
    }
    const MatchLookupResult existing_match = find_match_for_update(connection_, request.match_id);
    if (!existing_match.step.ok())
    {
        return rollback_and_return(transaction, connection_, {existing_match.step.state, std::nullopt, existing_match.step.error});
    }
    if (existing_match.create_request_id)
    {
        return rollback_and_return(transaction, connection_, {CreateMatchStates::MatchConflict, std::nullopt, {}});
    }
    step = require_no_active_assignments(connection_, request.first_player_id, request.second_player_id);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    step = insert_match(connection_, request);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    if (fault_point == CreateMatchFaultPoint::AfterMatchInsert)
    {
        return rollback_and_return(transaction, connection_, {CreateMatchStates::SqlError, std::nullopt, {0, "故障注入：写入比赛后"}});
    }
    step = insert_match_player(connection_, request.match_id, request.first_player_id);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    if (fault_point == CreateMatchFaultPoint::AfterFirstParticipantInsert)
    {
        return rollback_and_return(transaction, connection_, {CreateMatchStates::SqlError, std::nullopt, {0, "故障注入：写入第一名参与者后"}});
    }
    step = insert_match_player(connection_, request.match_id, request.second_player_id);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    step = insert_active_assignment(connection_, request.match_id, request.first_player_id);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    if (fault_point == CreateMatchFaultPoint::AfterFirstAssignmentInsert)
    {
        return rollback_and_return(transaction, connection_, {CreateMatchStates::SqlError, std::nullopt, {0, "故障注入：写入第一条活动分配后"}});
    }
    step = insert_active_assignment(connection_, request.match_id, request.second_player_id);
    if (!step.ok())
    {
        return rollback_and_return(transaction, connection_, {step.state, std::nullopt, step.error});
    }
    if (fault_point == CreateMatchFaultPoint::BeforeCommit)
    {
        return rollback_and_return(transaction, connection_, {CreateMatchStates::SqlError, std::nullopt, {0, "故障注入：提交前"}});
    }
    CreateMatchResult result{CreateMatchStates::Success, make_created_match(request), {}};
    step = transaction.commit(fault_point);
    if (!step.ok())
    {
        return {CreateMatchStates::CommitOutcomeUnknown, std::nullopt, step.error};
    }
    return result;
}

// 转换为查询分配的错误状态，保留原始 MySQL 错误码和信息。
GetPendingAssignmentResult pending_assignment_failure(const StepResult &failure)
{
    if (failure.state == CreateMatchStates::ConnectionError)
    {
        return {GetPendingAssignmentStates::ConnectionError, std::nullopt, failure.error};
    }
    if (failure.state == CreateMatchStates::RetryableError)
    {
        return {GetPendingAssignmentStates::RetryableError, std::nullopt, failure.error};
    }
    return {GetPendingAssignmentStates::SqlError, std::nullopt, failure.error};
}

// 读取玩家的活动分配和对手；无分配返回 NotFound，残留分配或对手异常返回 DataError。
GetPendingAssignmentResult MatchRepository::get_pending_assignment(std::uint64_t player_id)
{
    if (player_id <= 0)
    {
        return {GetPendingAssignmentStates::InvalidRequest, std::nullopt, {0, {"玩家 ID 不可用"}}};
    }
    if (connection_ == nullptr)
    {
        return {GetPendingAssignmentStates::ConnectionError, std::nullopt, {0, "MYSQL 连接失败"}};
    }
    MYSQL_STMT *new_statement = mysql_stmt_init(connection_);
    if (new_statement == nullptr)
    {
        return pending_assignment_failure(connection_failure(connection_));
    }
    MysqlStatement statement(new_statement);
    if (mysql_stmt_prepare(statement.get(), kFindPendingAssignmentSql, static_cast<unsigned long>(std::strlen(kFindPendingAssignmentSql))) != 0)
    {
        return pending_assignment_failure(statement_failure(statement.get()));
    }
    unsigned long long bound_player_id = static_cast<unsigned long long>(player_id);
    MYSQL_BIND parameter_bind[1]{};
    bind_unsigned_long_long(parameter_bind[0], bound_player_id);
    if (mysql_stmt_bind_param(statement.get(), parameter_bind) != 0)
    {
        return pending_assignment_failure(statement_failure(statement.get()));
    }
    if (mysql_stmt_execute(statement.get()) != 0)
    {
        return pending_assignment_failure(statement_failure(statement.get()));
    }
    MysqlStatementResult result(statement.get());
    std::array<char, 64> create_request_id_buffer{};
    unsigned long create_request_id_length = 0;
    bool create_request_id_is_null = false;
    bool create_request_id_error = false;
    std::array<char, 64> match_id_buffer{};
    unsigned long match_id_length = 0;
    bool match_id_is_null = false;
    bool match_id_error = false;
    unsigned long long opponent_player_id = 0;
    bool opponent_player_id_is_null = false;
    bool opponent_player_id_error = false;
    MYSQL_BIND result_bind[3]{};
    result_bind[0].buffer_type = MYSQL_TYPE_STRING;
    result_bind[0].buffer = create_request_id_buffer.data();
    result_bind[0].buffer_length = static_cast<unsigned long>(create_request_id_buffer.size());
    result_bind[0].length = &create_request_id_length;
    result_bind[0].is_null = &create_request_id_is_null;
    result_bind[0].error = &create_request_id_error;
    result_bind[1].buffer_type = MYSQL_TYPE_STRING;
    result_bind[1].buffer = match_id_buffer.data();
    result_bind[1].buffer_length = static_cast<unsigned long>(match_id_buffer.size());
    result_bind[1].length = &match_id_length;
    result_bind[1].is_null = &match_id_is_null;
    result_bind[1].error = &match_id_error;
    bind_unsigned_long_long(result_bind[2], opponent_player_id);
    result_bind[2].is_null = &opponent_player_id_is_null;
    result_bind[2].error = &opponent_player_id_error;
    if (mysql_stmt_bind_result(statement.get(), result_bind) != 0)
    {
        return pending_assignment_failure(statement_failure(statement.get()));
    }
    const int fetch_state = mysql_stmt_fetch(statement.get());
    if (fetch_state == MYSQL_NO_DATA)
    {
        return {GetPendingAssignmentStates::NotFound, std::nullopt, {}};
    }
    if (fetch_state == MYSQL_DATA_TRUNCATED)
    {
        return {GetPendingAssignmentStates::DataError, std::nullopt, {0, "活动分配字段被截断"}};
    }
    if (fetch_state != 0)
    {
        return pending_assignment_failure(statement_failure(statement.get()));
    }
    if (create_request_id_is_null || create_request_id_error || create_request_id_length == 0 ||
        create_request_id_length > create_request_id_buffer.size())
    {
        return {GetPendingAssignmentStates::DataError, std::nullopt, {0, "创建请求 ID 无效"}};
    }
    if (match_id_is_null || match_id_error || match_id_length == 0 || match_id_length > match_id_buffer.size())
    {
        return {GetPendingAssignmentStates::DataError, std::nullopt, {0, "比赛 ID 无效"}};
    }
    if (opponent_player_id_is_null || opponent_player_id_error || opponent_player_id == 0)
    {
        return {GetPendingAssignmentStates::DataError, std::nullopt, {0, "对手 ID 无效"}};
    }
    PendingAssignment assignment{};
    assignment.create_request_id = std::string(create_request_id_buffer.data(), static_cast<std::size_t>(create_request_id_length));
    assignment.match_id = std::string(match_id_buffer.data(), static_cast<std::size_t>(match_id_length));
    assignment.player_id = player_id;
    assignment.opponent_player_id = static_cast<std::uint64_t>(opponent_player_id);
    const int next_fetch_state = mysql_stmt_fetch(statement.get());
    if (next_fetch_state == 0 || next_fetch_state == MYSQL_DATA_TRUNCATED)
    {
        return {GetPendingAssignmentStates::DataError, std::nullopt, {0, "比赛包含多名对手"}};
    }
    if (next_fetch_state != MYSQL_NO_DATA)
    {
        return pending_assignment_failure(statement_failure(statement.get()));
    }
    return {GetPendingAssignmentStates::Found, assignment, {}};
}

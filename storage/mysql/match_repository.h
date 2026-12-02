#pragma once

#include <mysql.h>
#include <cstdint>
#include <optional>
#include <string>

enum class CreateMatchStates
{
    Success,
    Replayed,
    InvalidRequest,
    RequestConflict,
    MatchConflict,
    PlayerNotFound,
    PlayerAlreadyAssigned,
    RetryableError,
    CommitOutcomeUnknown,
    ConnectionError,
    SqlError,
    DataError
};

enum class CreateMatchFaultPoint
{
    None,
    AfterMatchInsert,
    AfterFirstParticipantInsert,
    AfterFirstAssignmentInsert,
    BeforeCommit,
    CommitAckLost
};

struct CreateMatchError
{
    unsigned int code{0};
    std::string message;
};

struct CreateMatchRequest
{
    std::string create_request_id;
    std::string match_id;
    std::uint64_t first_player_id{0};
    std::uint64_t second_player_id{0};
};

struct CreatedMatch
{
    std::string create_request_id;
    std::string match_id;
    std::uint64_t first_player_id{0};
    std::uint64_t second_player_id{0};
};

struct CreateMatchResult
{
    CreateMatchStates state{CreateMatchStates::DataError};
    std::optional<CreatedMatch> match;
    CreateMatchError error;
};

enum class GetPendingAssignmentStates
{
    Found,
    NotFound,
    InvalidRequest,
    RetryableError,
    ConnectionError,
    SqlError,
    DataError
};

struct PendingAssignment
{
    std::string create_request_id;
    std::string match_id;
    std::uint64_t player_id{0};
    std::uint64_t opponent_player_id{0};
};

struct GetPendingAssignmentResult
{
    GetPendingAssignmentStates state{GetPendingAssignmentStates::DataError};
    std::optional<PendingAssignment> assignment;
    CreateMatchError error;
};

class MatchRepository final
{
public:
    // 保存 MySQL 连接指针，连接所有权归调用方。
    explicit MatchRepository(MYSQL *connection) noexcept;
    // 使用默认析构，连接由调用方释放。
    ~MatchRepository() noexcept = default;
    // 仓储绑定到传入的连接，禁止拷贝与移动。
    MatchRepository(const MatchRepository &) = delete;
    MatchRepository &operator=(const MatchRepository &) = delete;
    MatchRepository(MatchRepository &&) = delete;
    MatchRepository &operator=(MatchRepository &&) = delete;
    // 原子创建比赛及双方活动分配；测试时可指定故障位置。
    CreateMatchResult create_match(const CreateMatchRequest &request, CreateMatchFaultPoint fault_point = CreateMatchFaultPoint::None);
    // 查询玩家当前待结算的比赛及对手；无活动分配时返回 NotFound。
    GetPendingAssignmentResult get_pending_assignment(std::uint64_t player_id);
private:
    MYSQL *connection_;
};

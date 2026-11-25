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

class MatchRepository final
{
public:
    explicit MatchRepository(MYSQL *connection) noexcept;
    ~MatchRepository() noexcept = default;
    MatchRepository(const MatchRepository &) = delete;
    MatchRepository &operator=(const MatchRepository &) = delete;
    MatchRepository(MatchRepository &&) = delete;
    MatchRepository &operator=(MatchRepository &&) = delete;
    CreateMatchResult create_match(const CreateMatchRequest &request, CreateMatchFaultPoint fault_point = CreateMatchFaultPoint::None);
private:
    MYSQL *connection_;
};

#pragma once
#include <cstdint>
#include <optional>
#include <string>

struct QueueObservation
{
    std::uint64_t player_id{0};
    std::uint64_t revision{0};
};

struct CreationIdentity
{
    std::string create_request_id;
    std::string match_id;
    std::uint64_t first_player_id{0};
    std::uint64_t second_player_id{0};
};

enum class CreationResolution
{
    ConfirmedCreated,
    ConfirmedNotCreated,
    OutcomeUnknown
};

enum class QueueOperationStates
{
    Queued,
    AlreadyQueued,
    Cancelled,
    NotQueued,
    Creating,
    OutcomeUnknown,
    ObservationChanged,
    InvalidArgument,
    InternalError,
    NotEnoughPlayers,
    Assigned,
    Requeued
};

struct QueueOperationResult
{
    QueueOperationStates states{QueueOperationStates::InternalError};
    std::optional<CreationIdentity> creation;
    std::string message;
};

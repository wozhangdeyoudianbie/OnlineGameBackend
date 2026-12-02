#pragma once
#include "match_queue.h"
#include "player_data/session_service.h"
#include "storage/mysql/match_repository.h"
#include <cstdint>
#include <optional>
#include <string>

enum class JoinQueueStates
{
    Queued,
    AlreadyQueued,
    Assigned,
    Creating,
    OutcomeUnknown,
    InvalidArgument,
    InvalidSession,
    Unavailable,
    StorageError,
    RetryLater,
    InternalError
};

struct JoinQueueResult
{
    JoinQueueStates states{JoinQueueStates::InternalError};
    std::optional<PendingAssignment> assignment;
    std::string message;
};

// 并发调用可共享匹配队列，各线程使用独立的 MySQL 和 Redis 连接。
class LobbyService final
{
public:
    // 保存会话服务、匹配队列和比赛仓储引用，依赖由调用方管理。
    LobbyService(SessionService &sessions, MatchQueue &queue, MatchRepository &matches) noexcept;
    // 校验会话并恢复已有分配；无活动分配时尝试加入队列。
    JoinQueueResult join_queue(std::uint64_t player_id, const std::string &token);
private:
    SessionService &sessions_;
    MatchQueue &queue_;
    MatchRepository &matches_;
};

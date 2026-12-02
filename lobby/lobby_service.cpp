#include "lobby_service.h"
#include <utility>

namespace
{
    constexpr int max_try_times = 2;
}

// 保存会话服务、匹配队列和比赛仓储引用，依赖由调用方管理。
LobbyService::LobbyService(SessionService &sessions, MatchQueue &queue, MatchRepository &matches) noexcept : sessions_(sessions), queue_(queue), matches_(matches)
{
}

// 校验会话并恢复已有分配；无活动分配时尝试加入队列。
JoinQueueResult LobbyService::join_queue(std::uint64_t player_id, const std::string &token)
{
    if (player_id <= 0 || token.empty())
    {
        return {JoinQueueStates::InvalidArgument, std::nullopt, "玩家 ID 必须大于 0，且会话 token 不能为空"};
    }
    for (int try_time = 0; try_time < max_try_times; ++try_time)
    {
        const QueueObservation observed = queue_.observe(player_id);
        const SessionResult session = sessions_.validate_session(player_id, token);
        switch (session.states)
        {
            case SessionStates::Success:
                break;
            case SessionStates::InvalidArgument:
                return {JoinQueueStates::InvalidArgument, std::nullopt, session.message};
            case SessionStates::InvalidSession:
                return {JoinQueueStates::InvalidSession, std::nullopt, session.message};
            case SessionStates::Unavailable:
                return {JoinQueueStates::Unavailable, std::nullopt, session.message};
            case SessionStates::StorageError:
                return {JoinQueueStates::StorageError, std::nullopt, session.message};
        }
        GetPendingAssignmentResult pending = matches_.get_pending_assignment(player_id);
        switch (pending.state)
        {
            case GetPendingAssignmentStates::Found:
                if (!pending.assignment)
                {
                    return {JoinQueueStates::StorageError, std::nullopt, "分配查询成功但未返回活动分配"};
                }
                return {JoinQueueStates::Assigned, std::move(pending.assignment), {}};
            case GetPendingAssignmentStates::NotFound:
                break;
            case GetPendingAssignmentStates::InvalidRequest:
                return {JoinQueueStates::InvalidArgument, std::nullopt, pending.error.message};
            case GetPendingAssignmentStates::ConnectionError:
            case GetPendingAssignmentStates::RetryableError:
                return {JoinQueueStates::Unavailable, std::nullopt, pending.error.message};
            case GetPendingAssignmentStates::SqlError:
            case GetPendingAssignmentStates::DataError:
                return {JoinQueueStates::StorageError, std::nullopt, pending.error.message};
        }
        const QueueOperationResult joined = queue_.try_join(observed, token);
        switch (joined.states)
        {
            case QueueOperationStates::Queued:
                return {JoinQueueStates::Queued, std::nullopt, joined.message};
            case QueueOperationStates::AlreadyQueued:
                return {JoinQueueStates::AlreadyQueued, std::nullopt, joined.message};
            case QueueOperationStates::Creating:
                return {JoinQueueStates::Creating, std::nullopt, joined.message};
            case QueueOperationStates::OutcomeUnknown:
                return {JoinQueueStates::OutcomeUnknown, std::nullopt, joined.message};
            case QueueOperationStates::InvalidArgument:
                return {JoinQueueStates::InvalidArgument, std::nullopt, joined.message};
            case QueueOperationStates::InternalError:
                return {JoinQueueStates::InternalError, std::nullopt, joined.message};
            case QueueOperationStates::ObservationChanged:
                continue;
            case QueueOperationStates::Cancelled:
            case QueueOperationStates::NotQueued:
            case QueueOperationStates::NotEnoughPlayers:
            case QueueOperationStates::Assigned:
            case QueueOperationStates::Requeued:
                return {JoinQueueStates::InternalError, std::nullopt, "排队返回了非预期状态"};
        }
    }
    return {JoinQueueStates::RetryLater, std::nullopt, "队列状态已变化，请重试"};
}

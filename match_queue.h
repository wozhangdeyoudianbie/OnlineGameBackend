#pragma once
#include "match_queue_types.h"
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>

class MatchQueue final
{
public:
    MatchQueue() = default;
    ~MatchQueue() = default;
    MatchQueue(const MatchQueue &) = delete;
    MatchQueue &operator=(const MatchQueue &) = delete;
    MatchQueue(MatchQueue &&) = delete;
    MatchQueue &operator=(MatchQueue &&) = delete;
    // 调用方已完成玩家 ID 的基本检查。
    QueueObservation observe(std::uint64_t player_id) const;
    // 调用方已验证 Session，并查询到没有 pending Assignment。
    QueueOperationResult try_join(const QueueObservation &observed, const std::string &token);
    QueueOperationResult try_cancel(const QueueObservation &observed);
    QueueOperationResult try_pair(const std::string &create_request_id, const std::string &match_id);
    // 按完整身份确认创建结果；记录已结束或身份不匹配时返回 ObservationChanged。
    QueueOperationResult resolve_creation(const CreationIdentity &identity, CreationResolution resolution);
private:
    friend class MatchQueueTestPeer;
    struct WaitingEntry
    {
        std::uint64_t player_id{0};
        std::string token;
        std::uint64_t queue_order{0};
    };
    enum class CreationPhase
    {
        Creating,
        OutcomeUnknown
    };
    struct CreationRecord
    {
        CreationIdentity identity;
        WaitingEntry first;
        WaitingEntry second;
        CreationPhase phase{CreationPhase::Creating};
    };
    using WaitingList = std::list<WaitingEntry>;
    mutable std::mutex mutex_;
    WaitingList waiting_;
    std::unordered_map<std::uint64_t, WaitingList::iterator> waiting_index_;
    std::unordered_map<std::uint64_t, std::uint64_t> revisions_;
    std::unordered_map<std::string, CreationRecord> creations_;
    std::unordered_map<std::uint64_t, std::string> player_creations_;
    std::uint64_t next_queue_order_{1};
};

#include "match_queue.h"
#include <limits>
#include <stdexcept>

QueueObservation MatchQueue::observe(std::uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = revisions_.find(player_id);
    if (it == revisions_.end())
    {
        return {player_id, 0};
    }
    return {player_id, it->second};
}

QueueOperationResult MatchQueue::try_cancel(const QueueObservation &observed)
{
    try
    {
        std::uint64_t playerid = observed.player_id;
        std::uint64_t revisionsid = observed.revision;
        if (playerid <= 0)
        {
            return {QueueOperationStates::InvalidArgument, {}, {}};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto revision_it = revisions_.find(playerid);
        const std::uint64_t cur_revision = (revision_it == revisions_.end() ? 0 : revision_it->second);
        if (cur_revision != revisionsid)
        {
            return {QueueOperationStates::ObservationChanged, {}, {}};
        }
        auto creation_it = player_creations_.find(playerid);
        if (creation_it != player_creations_.end())
        {
            auto record_it = creations_.find(creation_it->second);
            if (record_it == creations_.end() || record_it->second.identity.create_request_id != creation_it->second)
            {
                return {QueueOperationStates::InternalError, {}, {}};
            }
            const CreationRecord &record = record_it->second;
            if (record.identity.first_player_id != playerid && record.identity.second_player_id != playerid)
            {
                return {QueueOperationStates::InternalError, {}, {}};
            }
            if (record.phase == CreationPhase::Creating)
            {
                return {QueueOperationStates::Creating, record.identity, {}};
            }
            return {QueueOperationStates::OutcomeUnknown, record.identity, {}};
        }
        auto waiting_it = waiting_index_.find(playerid);
        if (waiting_it == waiting_index_.end())
        {
            return {QueueOperationStates::NotQueued, {}, {}};
        }
        if (waiting_it->second->player_id != playerid)
        {
            return {QueueOperationStates::InternalError, {}, {}};
        }
        if (revision_it == revisions_.end())
        {
            return {QueueOperationStates::InternalError, {}, "等待玩家缺少修订号记录"};
        }
        if (revision_it->second == std::numeric_limits<std::uint64_t>::max())
        {
            return {QueueOperationStates::InternalError, {}, "玩家修订号已达到上限"};
        }
        QueueOperationResult cancelled{QueueOperationStates::Cancelled, {}, "已取消排队"};
        waiting_.erase(waiting_it->second);
        waiting_index_.erase(waiting_it);
        ++revision_it->second;
        return cancelled;
    }
    catch (...)
    {
        return {QueueOperationStates::InternalError, {}, {}};
    }
}

QueueOperationResult MatchQueue::try_join(const QueueObservation &observed, const std::string &token)
{
    try
    {
        std::uint64_t playerid = observed.player_id;
        std::uint64_t revisionid = observed.revision;
        if (playerid <= 0 || token.empty())
        {
            return {QueueOperationStates::InvalidArgument, {}, {}};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto revision_it = revisions_.find(playerid);
        const std::uint64_t cur_revision = (revision_it == revisions_.end() ? 0 : revision_it->second);
        if (cur_revision != revisionid)
        {
            return {QueueOperationStates::ObservationChanged, {}, {}};
        }
        auto creation_it = player_creations_.find(playerid);
        if (creation_it != player_creations_.end())
        {
            auto record_it = creations_.find(creation_it->second);
            if (record_it == creations_.end() || record_it->second.identity.create_request_id != creation_it->second)
            {
                return {QueueOperationStates::InternalError, {}, {}};
            }
            const CreationRecord &record = record_it->second;
            if (record.identity.first_player_id != playerid && record.identity.second_player_id != playerid)
            {
                return {QueueOperationStates::InternalError, {}, {}};
            }
            if (record.phase == CreationPhase::Creating)
            {
                return {QueueOperationStates::Creating, record.identity, {}};
            }
            return {QueueOperationStates::OutcomeUnknown, record.identity, {}};
        }
        auto waiting_it = waiting_index_.find(playerid);
        if (waiting_it != waiting_index_.end())
        {
            if (waiting_it->second->player_id != playerid || revision_it == revisions_.end())
            {
                return {QueueOperationStates::InternalError, {}, "队列状态不一致"};
            }
            if (waiting_it->second->token != token)
            {
                if (cur_revision == std::numeric_limits<std::uint64_t>::max())
                {
                    return {QueueOperationStates::InternalError, {}, "玩家修订号已达到上限"};
                }
                std::string refreshed_token = token;
                waiting_it->second->token.swap(refreshed_token);
                ++revision_it->second;
            }
            return {QueueOperationStates::AlreadyQueued, {}, {}};
        }
        const auto max_value = std::numeric_limits<std::uint64_t>::max();
        if (cur_revision == max_value || next_queue_order_ == max_value)
        {
            return {QueueOperationStates::InternalError, {}, {"修订号或排队序号抵达上限"}};
        }
        auto [join_revision_it, revision_inserted] = revisions_.try_emplace(playerid, cur_revision);
        try
        {
            auto entry_it = waiting_.insert(waiting_.end(), WaitingEntry{playerid, token, next_queue_order_});
            try
            {
                auto inserted = waiting_index_.emplace(playerid, entry_it);
                if (!inserted.second)
                {
                    throw std::logic_error("等待索引已存在");
                }
            }
            catch (...)
            {
                waiting_.erase(entry_it);
                throw;
            }
        }
        catch (...)
        {
            if (revision_inserted)
            {
                revisions_.erase(join_revision_it);
            }
            throw;
        }
        ++join_revision_it->second;
        ++next_queue_order_;
        return {QueueOperationStates::Queued, {}, {}};
    }
    catch (...)
    {
        return {QueueOperationStates::InternalError, {}, {}};
    }
}

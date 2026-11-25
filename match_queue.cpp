#include "match_queue.h"
#include <limits>
#include <stdexcept>
#include <utility>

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

QueueOperationResult MatchQueue::try_pair(const std::string &create_request_id, const std::string &match_id)
{
    try
    {
        if (create_request_id.empty() || match_id.empty())
        {
            return {QueueOperationStates::InvalidArgument, {}, "创建请求 ID 和比赛 ID 不能为空"};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto creation_it = creations_.find(create_request_id);
        if (creation_it != creations_.end())
        {
            const CreationRecord &record = creation_it->second;
            const std::uint64_t first_id = record.identity.first_player_id;
            const std::uint64_t second_id = record.identity.second_player_id;
            if (record.identity.create_request_id != creation_it->first || first_id == 0 || second_id == 0 || first_id == second_id || record.first.player_id != first_id || record.second.player_id != second_id)
            {
                return {QueueOperationStates::InternalError, {}, "创建记录身份不一致"};
            }
            auto first_creation = player_creations_.find(first_id);
            auto second_creation = player_creations_.find(second_id);
            if (first_creation == player_creations_.end() || second_creation == player_creations_.end())
            {
                return {QueueOperationStates::InternalError, {}, "创建记录缺少玩家占用"};
            }
            if (first_creation->second != create_request_id || second_creation->second != create_request_id || waiting_index_.find(first_id) != waiting_index_.end() || waiting_index_.find(second_id) != waiting_index_.end())
            {
                return {QueueOperationStates::InternalError, {}, "创建记录与玩家占用或等待状态不一致"};
            }
            if (record.identity.match_id != match_id)
            {
                return {QueueOperationStates::InvalidArgument, {}, {"同一个创建请求不允许对应不同比赛 ID "}};
            }
            if (record.phase == CreationPhase::Creating)
            {
                return {QueueOperationStates::Creating, record.identity, {}};
            }
            return {QueueOperationStates::OutcomeUnknown, record.identity, {}};
        }
        if (waiting_.size() < 2)
        {
            return {QueueOperationStates::NotEnoughPlayers, {}, "玩家数量不足 无法匹配"};
        }
        auto first_player = waiting_.begin();
        auto second_player = first_player;
        second_player++;
        const std::uint64_t first_id = first_player->player_id;
        const std::uint64_t second_id = second_player->player_id;
        if (first_id <= 0 || second_id <= 0 || first_id == second_id)
        {
            return {QueueOperationStates::InternalError, {}, "等待玩家 ID 无效或重复"};
        }
        auto first_index = waiting_index_.find(first_id);
        auto second_index = waiting_index_.find(second_id);
        if (first_index == waiting_index_.end() || second_index == waiting_index_.end())
        {
            return {QueueOperationStates::InternalError, {}, "等待玩家缺少索引"};
        }
        if (first_index->second != first_player || second_index->second != second_player)
        {
            return {QueueOperationStates::InternalError, {}, "等待索引与队列节点不一致"};
        }
        auto first_revision = revisions_.find(first_id);
        auto second_revision = revisions_.find(second_id);
        if (first_revision == revisions_.end() || second_revision == revisions_.end())
        {
            return {QueueOperationStates::InternalError, {}, "等待玩家缺少修订号"};
        }
        const auto max_revision = std::numeric_limits<std::uint64_t>::max();
        if (first_revision->second >= max_revision - 1 || second_revision->second >= max_revision - 1)
        {
            return {QueueOperationStates::InternalError, {}, "玩家修订号没有足够的状态转换空间"};
        }
        if (player_creations_.find(first_id) != player_creations_.end() || player_creations_.find(second_id) != player_creations_.end())
        {
            return {QueueOperationStates::InternalError, {}, "等待玩家已被创建请求占用"};
        }
        CreationRecord record;
        record.identity = {create_request_id, match_id, first_id, second_id};
        record.first = *first_player;
        record.second = *second_player;
        record.phase = CreationPhase::Creating;
        QueueOperationResult paired{QueueOperationStates::Creating, record.identity, {}};
        auto [record_it, record_inserted] = creations_.emplace(create_request_id, std::move(record));
        if (!record_inserted)
        {
            return {QueueOperationStates::InternalError, {}, "创建记录插入失败"};
        }
        bool first_linked = false;
        bool second_linked = false;
        try
        {
            first_linked = player_creations_.emplace(first_id, create_request_id).second;
            if (!first_linked)
            {
                throw std::logic_error("第一位玩家创建占用插入失败");
            }
            second_linked = player_creations_.emplace(second_id, create_request_id).second;
            if (!second_linked)
            {
                throw std::logic_error("第二位玩家创建占用插入失败");
            }
        }
        catch (...)
        {
            if (second_linked)
            {
                player_creations_.erase(second_id);
            }
            if (first_linked)
            {
                player_creations_.erase(first_id);
            }
            creations_.erase(record_it);
            throw;
        }
        waiting_index_.erase(first_index);
        waiting_index_.erase(second_index);
        waiting_.erase(first_player);
        waiting_.erase(second_player);
        ++first_revision->second;
        ++second_revision->second;
        return paired;
    }
    catch (...)
    {
        return {QueueOperationStates::InternalError, {}, {}};
    }
}

QueueOperationResult MatchQueue::resolve_creation(const CreationIdentity &identity, CreationResolution resolution)
{
    try
    {
        if (identity.create_request_id.empty() || identity.match_id.empty() || identity.first_player_id == 0 || identity.second_player_id == 0 || identity.first_player_id == identity.second_player_id)
        {
            return {QueueOperationStates::InvalidArgument, {}, "创建身份无效"};
        }
        if (resolution != CreationResolution::ConfirmedCreated && resolution != CreationResolution::ConfirmedNotCreated && resolution != CreationResolution::OutcomeUnknown)
        {
            return {QueueOperationStates::InvalidArgument, {}, "创建结果无效"};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto record_it = creations_.find(identity.create_request_id);
        if (record_it == creations_.end())
        {
            return {QueueOperationStates::ObservationChanged, {}, "创建记录已不存在"};
        }
        CreationRecord &record = record_it->second;
        const std::uint64_t first_id = record.identity.first_player_id;
        const std::uint64_t second_id = record.identity.second_player_id;
        if (record.identity.create_request_id != record_it->first || record.identity.match_id.empty() || first_id == 0 || second_id == 0 || first_id == second_id || record.first.player_id != first_id || record.second.player_id != second_id)
        {
            return {QueueOperationStates::InternalError, {}, "创建记录身份不一致"};
        }
        if (record.phase != CreationPhase::Creating && record.phase != CreationPhase::OutcomeUnknown)
        {
            return {QueueOperationStates::InternalError, {}, "创建记录阶段无效"};
        }
        if (record.identity.match_id != identity.match_id || first_id != identity.first_player_id || second_id != identity.second_player_id)
        {
            return {QueueOperationStates::ObservationChanged, {}, "创建身份已变化"};
        }
        auto first_creation = player_creations_.find(first_id);
        auto second_creation = player_creations_.find(second_id);
        if (first_creation == player_creations_.end() || second_creation == player_creations_.end())
        {
            return {QueueOperationStates::InternalError, {}, "创建记录缺少玩家占用"};
        }
        if (first_creation->second != identity.create_request_id || second_creation->second != identity.create_request_id || waiting_index_.find(first_id) != waiting_index_.end() || waiting_index_.find(second_id) != waiting_index_.end())
        {
            return {QueueOperationStates::InternalError, {}, "创建记录与玩家占用或等待状态不一致"};
        }
        auto first_revision = revisions_.find(first_id);
        auto second_revision = revisions_.find(second_id);
        if (first_revision == revisions_.end() || second_revision == revisions_.end())
        {
            return {QueueOperationStates::InternalError, {}, "创建玩家缺少修订号"};
        }
        if (resolution == CreationResolution::OutcomeUnknown)
        {
            QueueOperationResult unknown{QueueOperationStates::OutcomeUnknown, record.identity, {}};
            record.phase = CreationPhase::OutcomeUnknown;
            return unknown;
        }
        const auto max_revision = std::numeric_limits<std::uint64_t>::max();
        if (first_revision->second == max_revision || second_revision->second == max_revision)
        {
            return {QueueOperationStates::InternalError, {}, "玩家修订号已达到上限"};
        }
        const auto state = resolution == CreationResolution::ConfirmedCreated ? QueueOperationStates::Assigned : QueueOperationStates::Requeued;
        QueueOperationResult resolved{state, record.identity, {}};
        if (resolution == CreationResolution::ConfirmedNotCreated)
        {
            if (record.first.token.empty() || record.second.token.empty() || record.first.queue_order == 0 || record.first.queue_order >= record.second.queue_order || record.second.queue_order >= next_queue_order_)
            {
                return {QueueOperationStates::InternalError, {}, "创建记录的原排队信息无效"};
            }
            auto first_position = waiting_.end();
            auto second_position = waiting_.end();
            std::uint64_t previous_order = 0;
            for (auto it = waiting_.begin(); it != waiting_.end(); ++it)
            {
                if (it->player_id == first_id || it->player_id == second_id || it->queue_order <= previous_order || it->queue_order == record.first.queue_order || it->queue_order == record.second.queue_order)
                {
                    return {QueueOperationStates::InternalError, {}, "等待队列与原排队信息不一致"};
                }
                previous_order = it->queue_order;
                if (first_position == waiting_.end() && it->queue_order > record.first.queue_order)
                {
                    first_position = it;
                }
                if (second_position == waiting_.end() && it->queue_order > record.second.queue_order)
                {
                    second_position = it;
                }
            }
            WaitingList restored;
            restored.push_back(record.first);
            restored.push_back(record.second);
            auto first_waiter = restored.begin();
            auto second_waiter = first_waiter;
            ++second_waiter;
            bool first_indexed = false;
            bool second_indexed = false;
            try
            {
                first_indexed = waiting_index_.emplace(first_id, first_waiter).second;
                if (!first_indexed)
                {
                    throw std::logic_error("第一位玩家等待索引恢复失败");
                }
                second_indexed = waiting_index_.emplace(second_id, second_waiter).second;
                if (!second_indexed)
                {
                    throw std::logic_error("第二位玩家等待索引恢复失败");
                }
            }
            catch (...)
            {
                if (second_indexed)
                {
                    waiting_index_.erase(second_id);
                }
                if (first_indexed)
                {
                    waiting_index_.erase(first_id);
                }
                throw;
            }
            waiting_.splice(first_position, restored, first_waiter);
            waiting_.splice(second_position, restored, second_waiter);
        }
        ++first_revision->second;
        ++second_revision->second;
        player_creations_.erase(first_creation);
        player_creations_.erase(second_creation);
        creations_.erase(record_it);
        return resolved;
    }
    catch (...)
    {
        return {QueueOperationStates::InternalError, {}, {}};
    }
}

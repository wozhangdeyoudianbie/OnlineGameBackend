#include "match_queue.h"
#include <gtest/gtest.h>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <limits>
#include <new>
#include <thread>
#include <vector>

namespace AllocationFailure
{
    thread_local long remaining = -1;
}

void *operator new(std::size_t size)
{
    if (AllocationFailure::remaining == 0)
    {
        AllocationFailure::remaining = -1;
        throw std::bad_alloc();
    }
    if (AllocationFailure::remaining > 0)
    {
        --AllocationFailure::remaining;
    }
    if (void *memory = std::malloc(size == 0 ? 1 : size))
    {
        return memory;
    }
    throw std::bad_alloc();
}

void *operator new[](std::size_t size)
{
    return ::operator new(size);
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
    try
    {
        return ::operator new(size);
    }
    catch (...)
    {
        return nullptr;
    }
}

void *operator new[](std::size_t size, const std::nothrow_t &) noexcept
{
    try
    {
        return ::operator new[](size);
    }
    catch (...)
    {
        return nullptr;
    }
}

void operator delete(void *memory) noexcept
{
    std::free(memory);
}

void operator delete[](void *memory) noexcept
{
    std::free(memory);
}

void operator delete(void *memory, std::size_t) noexcept
{
    std::free(memory);
}

void operator delete[](void *memory, std::size_t) noexcept
{
    std::free(memory);
}

void operator delete(void *memory, const std::nothrow_t &) noexcept
{
    std::free(memory);
}

void operator delete[](void *memory, const std::nothrow_t &) noexcept
{
    std::free(memory);
}

class MatchQueueTestPeer final
{
public:
    static std::vector<std::uint64_t> waiting_players(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        std::vector<std::uint64_t> players;
        for (const auto &entry : queue.waiting_)
        {
            players.push_back(entry.player_id);
        }
        return players;
    }

    static std::size_t waiting_index_size(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.waiting_index_.size();
    }

    static std::size_t revision_size(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.revisions_.size();
    }

    static std::uint64_t revision(const MatchQueue &queue, std::uint64_t player_id)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.revisions_.at(player_id);
    }

    static std::string token(const MatchQueue &queue, std::uint64_t player_id)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.waiting_index_.at(player_id)->token;
    }

    static std::uint64_t queue_order(const MatchQueue &queue, std::uint64_t player_id)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.waiting_index_.at(player_id)->queue_order;
    }

    static std::uint64_t next_queue_order(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.next_queue_order_;
    }

    static bool consistent(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        if (queue.waiting_.size() != queue.waiting_index_.size())
        {
            return false;
        }
        for (auto it = queue.waiting_.begin(); it != queue.waiting_.end(); ++it)
        {
            auto index_it = queue.waiting_index_.find(it->player_id);
            if (index_it == queue.waiting_index_.end() || index_it->second != it)
            {
                return false;
            }
            if (queue.revisions_.find(it->player_id) == queue.revisions_.end())
            {
                return false;
            }
        }
        return true;
    }

    static void seed_waiting(MatchQueue &queue, std::uint64_t player_id, const std::string &token,
                             std::uint64_t revision, std::uint64_t queue_order, bool keep_revision = true)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        auto entry_it = queue.waiting_.insert(queue.waiting_.end(), {player_id, token, queue_order});
        queue.waiting_index_.emplace(player_id, entry_it);
        if (keep_revision)
        {
            queue.revisions_.emplace(player_id, revision);
        }
        if (queue_order != std::numeric_limits<std::uint64_t>::max() &&
            queue.next_queue_order_ <= queue_order)
        {
            queue.next_queue_order_ = queue_order + 1;
        }
    }

    static void set_revision(MatchQueue &queue, std::uint64_t player_id, std::uint64_t revision)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        queue.revisions_[player_id] = revision;
    }

    static void set_next_queue_order(MatchQueue &queue, std::uint64_t queue_order)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        queue.next_queue_order_ = queue_order;
    }

    static void seed_creation(MatchQueue &queue, bool outcome_unknown)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        MatchQueue::CreationRecord record;
        record.identity = {std::string(128, 'r'), std::string(128, 'm'), 1, 2};
        record.first = {1, "token-1", 1};
        record.second = {2, "token-2", 2};
        record.phase = outcome_unknown ? MatchQueue::CreationPhase::OutcomeUnknown : MatchQueue::CreationPhase::Creating;
        const std::string request_id = record.identity.create_request_id;
        queue.creations_.emplace(request_id, std::move(record));
        queue.player_creations_.emplace(1, request_id);
        queue.player_creations_.emplace(2, request_id);
        queue.revisions_.emplace(1, 7);
        queue.revisions_.emplace(2, 7);
        queue.next_queue_order_ = 3;
    }

    static void erase_creation_record(MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        queue.creations_.erase(queue.player_creations_.at(2));
    }

    static void change_creation_request_id(MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        queue.creations_.at(queue.player_creations_.at(2)).identity.create_request_id = "wrong-request";
    }

    static void remove_player_from_creation(MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        auto &identity = queue.creations_.at(queue.player_creations_.at(2)).identity;
        identity.first_player_id = 3;
        identity.second_player_id = 4;
    }

    static std::size_t creation_count(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.creations_.size();
    }

    static std::size_t player_creation_count(const MatchQueue &queue)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        return queue.player_creations_.size();
    }

    static void corrupt_pair_creation(MatchQueue &queue, std::size_t corruption)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        auto &record = queue.creations_.at(std::string(128, 'r'));
        switch (corruption)
        {
        case 0: record.identity.create_request_id = "wrong-request"; break;
        case 1: record.first.player_id = 3; break;
        case 2: record.second.player_id = 3; break;
        case 3: record.identity.first_player_id = record.first.player_id = 0; break;
        case 4: record.identity.second_player_id = record.second.player_id = 0; break;
        case 5: record.identity.second_player_id = record.second.player_id = record.identity.first_player_id; break;
        case 6: queue.player_creations_.erase(1); break;
        case 7: queue.player_creations_.erase(2); break;
        case 8: queue.player_creations_.at(1) = "wrong-request"; break;
        case 9: queue.player_creations_.at(2) = "wrong-request"; break;
        case 10:
        case 11:
        {
            const auto &entry = corruption == 10 ? record.first : record.second;
            auto entry_it = queue.waiting_.insert(queue.waiting_.end(), entry);
            queue.waiting_index_.emplace(entry.player_id, entry_it);
            break;
        }
        }
    }

    static void erase_revision(MatchQueue &queue, std::uint64_t player_id)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        queue.revisions_.erase(player_id);
    }

    static void corrupt_restore_information(MatchQueue &queue, int corruption)
    {
        std::lock_guard<std::mutex> lock(queue.mutex_);
        auto &record = queue.creations_.at(std::string(128, 'r'));
        switch (corruption)
        {
        case 0: record.first.token.clear(); break;
        case 1: record.second.token.clear(); break;
        case 2: record.first.queue_order = 0; break;
        case 3: record.second.queue_order = record.first.queue_order; break;
        case 4: std::swap(record.first.queue_order, record.second.queue_order); break;
        case 5: record.second.queue_order = queue.next_queue_order_; break;
        }
    }
};

namespace
{
    using State = QueueOperationStates;
    using Resolution = CreationResolution;

    void expect_creation(const QueueOperationResult &result, State expected)
    {
        ASSERT_EQ(result.states, expected);
        ASSERT_TRUE(result.creation);
        EXPECT_EQ(result.creation->create_request_id, std::string(128, 'r'));
        EXPECT_EQ(result.creation->match_id, std::string(128, 'm'));
        EXPECT_EQ(result.creation->first_player_id, 1U);
        EXPECT_EQ(result.creation->second_player_id, 2U);
    }

    TEST(MatchQueueTest, ObserveAndInvalidArgumentsDoNotCreateState)
    {
        MatchQueue queue;
        const QueueObservation observed = queue.observe(42);
        EXPECT_EQ(observed.player_id, 42U);
        EXPECT_EQ(observed.revision, 0U);
        EXPECT_EQ(MatchQueueTestPeer::revision_size(queue), 0U);
        EXPECT_EQ(queue.try_join({0, 0}, "token").states, State::InvalidArgument);
        EXPECT_EQ(queue.try_join({42, 0}, "").states, State::InvalidArgument);
        EXPECT_EQ(queue.try_cancel({0, 0}).states, State::InvalidArgument);
        EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
    }

    TEST(MatchQueueTest, DuplicateJoinRefreshesTokenWithoutChangingPosition)
    {
        MatchQueue queue;
        EXPECT_EQ(queue.try_join(queue.observe(1), "token-A").states, State::Queued);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 1U);
        EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 1), 1U);

        const QueueObservation same_token = queue.observe(1);
        EXPECT_EQ(queue.try_join(same_token, "token-A").states, State::AlreadyQueued);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 1U);

        const QueueObservation old_observation = queue.observe(1);
        EXPECT_EQ(queue.try_join(old_observation, "token-B").states, State::AlreadyQueued);
        EXPECT_EQ(MatchQueueTestPeer::token(queue, 1), "token-B");
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 2U);
        EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 1), 1U);
        EXPECT_EQ(MatchQueueTestPeer::next_queue_order(queue), 2U);
        EXPECT_EQ(queue.try_cancel(old_observation).states, State::ObservationChanged);
    }

    TEST(MatchQueueTest, CancelAndRejoinMovePlayerToCurrentTail)
    {
        MatchQueue queue;
        ASSERT_EQ(queue.try_join(queue.observe(1), "token-1").states, State::Queued);
        ASSERT_EQ(queue.try_join(queue.observe(2), "token-2").states, State::Queued);
        ASSERT_EQ(queue.try_join(queue.observe(3), "token-3").states, State::Queued);

        const QueueObservation old_cancel = queue.observe(2);
        EXPECT_EQ(queue.try_cancel(old_cancel).states, State::Cancelled);
        EXPECT_EQ(queue.try_cancel(old_cancel).states, State::ObservationChanged);
        EXPECT_EQ(queue.try_cancel(queue.observe(2)).states, State::NotQueued);
        ASSERT_EQ(queue.try_join(queue.observe(2), "token-new").states, State::Queued);

        EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{1, 3, 2}));
        EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 1), 1U);
        EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 3), 3U);
        EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 2), 4U);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 3U);
        EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
    }

    TEST(MatchQueueTest, CreatingAndUnknownStatesRetainOriginalIdentity)
    {
        for (const bool outcome_unknown : {false, true})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, outcome_unknown);
            const State expected = outcome_unknown ? State::OutcomeUnknown : State::Creating;
            expect_creation(queue.try_join({2, 7}, "new-token"), expected);
            expect_creation(queue.try_cancel({2, 7}), expected);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
        }
    }

    TEST(MatchQueueTest, InconsistentCreationRecordsReturnInternalError)
    {
        for (int corruption = 0; corruption < 3; ++corruption)
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, false);
            if (corruption == 0)
            {
                MatchQueueTestPeer::erase_creation_record(queue);
            }
            else if (corruption == 1)
            {
                MatchQueueTestPeer::change_creation_request_id(queue);
            }
            else
            {
                MatchQueueTestPeer::remove_player_from_creation(queue);
            }
            EXPECT_EQ(queue.try_join({2, 7}, "token").states, State::InternalError);
            EXPECT_EQ(queue.try_cancel({2, 7}).states, State::InternalError);
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
        }
    }

    TEST(MatchQueueTest, MissingRevisionAndCounterLimitsPreserveState)
    {
        const std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
        MatchQueue missing_revision;
        MatchQueueTestPeer::seed_waiting(missing_revision, 2, "token", 0, 1, false);
        EXPECT_EQ(missing_revision.try_join({2, 0}, "token").states, State::InternalError);
        EXPECT_EQ(missing_revision.try_cancel({2, 0}).states, State::InternalError);
        EXPECT_EQ(MatchQueueTestPeer::waiting_players(missing_revision), (std::vector<std::uint64_t>{2}));

        MatchQueue maximum_revision;
        MatchQueueTestPeer::seed_waiting(maximum_revision, 2, "token", maximum, 1);
        EXPECT_EQ(maximum_revision.try_join({2, maximum}, "token").states, State::AlreadyQueued);
        EXPECT_EQ(maximum_revision.try_join({2, maximum}, "new-token").states, State::InternalError);
        EXPECT_EQ(maximum_revision.try_cancel({2, maximum}).states, State::InternalError);
        EXPECT_EQ(MatchQueueTestPeer::token(maximum_revision, 2), "token");

        MatchQueue maximum_order;
        MatchQueueTestPeer::set_next_queue_order(maximum_order, maximum);
        EXPECT_EQ(maximum_order.try_join({2, 0}, "token").states, State::InternalError);
        EXPECT_TRUE(MatchQueueTestPeer::waiting_players(maximum_order).empty());

        MatchQueue last_value;
        MatchQueueTestPeer::set_revision(last_value, 2, maximum - 1);
        MatchQueueTestPeer::set_next_queue_order(last_value, maximum - 1);
        EXPECT_EQ(last_value.try_join({2, maximum - 1}, "token").states, State::Queued);
        EXPECT_EQ(MatchQueueTestPeer::revision(last_value, 2), maximum);
        EXPECT_EQ(MatchQueueTestPeer::queue_order(last_value, 2), maximum - 1);
        EXPECT_EQ(MatchQueueTestPeer::next_queue_order(last_value), maximum);
    }

    TEST(MatchQueueTest, PairRejectsInsufficientRevisionSpaceWithoutMutation)
    {
        const auto maximum = std::numeric_limits<std::uint64_t>::max();
        for (const std::uint64_t player_id : {1, 2})
        {
            for (const auto revision : {maximum - 1, maximum})
            {
                SCOPED_TRACE(player_id);
                SCOPED_TRACE(revision);
                MatchQueue queue;
                MatchQueueTestPeer::seed_waiting(queue, 1, "token-1", 7, 1);
                MatchQueueTestPeer::seed_waiting(queue, 2, "token-2", 7, 2);
                MatchQueueTestPeer::set_revision(queue, player_id, revision);
                const auto result = queue.try_pair("request-1", "match-1");
                EXPECT_EQ(result.states, State::InternalError);
                EXPECT_FALSE(result.creation);
                EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{1, 2}));
                EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), player_id == 1 ? revision : 7);
                EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), player_id == 2 ? revision : 7);
                EXPECT_EQ(MatchQueueTestPeer::token(queue, 1), "token-1");
                EXPECT_EQ(MatchQueueTestPeer::token(queue, 2), "token-2");
                EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 1), 1U);
                EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, 2), 2U);
                EXPECT_EQ(MatchQueueTestPeer::next_queue_order(queue), 3U);
                EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 0U);
                EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 0U);
                EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
            }
        }
    }

    TEST(MatchQueueTest, PairAllowsTwoRemainingRevisionIncrements)
    {
        const auto maximum = std::numeric_limits<std::uint64_t>::max();
        MatchQueue queue;
        MatchQueueTestPeer::seed_waiting(queue, 1, "token-1", maximum - 2, 1);
        MatchQueueTestPeer::seed_waiting(queue, 2, "token-2", maximum - 2, 2);
        const auto result = queue.try_pair("request-1", "match-1");
        ASSERT_EQ(result.states, State::Creating);
        ASSERT_TRUE(result.creation);
        EXPECT_EQ(result.creation->create_request_id, "request-1");
        EXPECT_EQ(result.creation->match_id, "match-1");
        EXPECT_EQ(result.creation->first_player_id, 1U);
        EXPECT_EQ(result.creation->second_player_id, 2U);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), maximum - 1);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), maximum - 1);
        EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
        EXPECT_EQ(MatchQueueTestPeer::waiting_index_size(queue), 0U);
        EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
        EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
        EXPECT_EQ(queue.try_pair("request-1", "match-1").states, State::Creating);
        EXPECT_EQ(queue.try_cancel(queue.observe(1)).states, State::Creating);
        EXPECT_EQ(queue.try_cancel(queue.observe(2)).states, State::Creating);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), maximum - 1);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), maximum - 1);
    }

    TEST(MatchQueueTest, PairReplayRetainsIdentityAndPhaseWithoutWaitingPlayers)
    {
        for (const bool outcome_unknown : {false, true})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, outcome_unknown);
            const State expected = outcome_unknown ? State::OutcomeUnknown : State::Creating;
            expect_creation(queue.try_pair(std::string(128, 'r'), std::string(128, 'm')), expected);
            EXPECT_EQ(queue.try_pair(std::string(128, 'r'), "different-match").states, State::InvalidArgument);
            expect_creation(queue.try_cancel(queue.observe(1)), expected);
            expect_creation(queue.try_cancel(queue.observe(2)), expected);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
            EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
        }
    }

    TEST(MatchQueueTest, PairReplayRejectsBrokenCreationInvariantsWithoutMutation)
    {
        const std::vector<std::string> corruptions{"request ID", "first entry ID", "second entry ID", "zero first ID", "zero second ID", "duplicate player", "missing first link", "missing second link", "wrong first link", "wrong second link", "first also waiting", "second also waiting"};
        for (const bool outcome_unknown : {false, true})
        {
            SCOPED_TRACE(outcome_unknown);
            for (std::size_t corruption = 0; corruption < corruptions.size(); ++corruption)
            {
                SCOPED_TRACE(corruptions[corruption]);
                MatchQueue queue;
                MatchQueueTestPeer::seed_creation(queue, outcome_unknown);
                MatchQueueTestPeer::corrupt_pair_creation(queue, corruption);
                const auto waiting_before = MatchQueueTestPeer::waiting_players(queue);
                const auto index_size_before = MatchQueueTestPeer::waiting_index_size(queue);
                const auto links_before = MatchQueueTestPeer::player_creation_count(queue);
                for (int retry = 0; retry < 2; ++retry)
                {
                    const auto result = queue.try_pair(std::string(128, 'r'), std::string(128, 'm'));
                    EXPECT_EQ(result.states, State::InternalError);
                    EXPECT_FALSE(result.creation);
                    EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), waiting_before);
                    EXPECT_EQ(MatchQueueTestPeer::waiting_index_size(queue), index_size_before);
                    EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), links_before);
                    EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
                    EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
                    EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
                }
            }
        }
    }

    TEST(MatchQueueTest, ResolveCreatedReleasesBothPlayersAndAdvancesRevisions)
    {
        for (const bool outcome_unknown : {false, true})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, outcome_unknown);
            MatchQueueTestPeer::seed_waiting(queue, 3, "token-3", 1, 3);
            const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
            expect_creation(queue.resolve_creation(identity, Resolution::ConfirmedCreated), State::Assigned);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 0U);
            EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 0U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 8U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 8U);
            EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{3}));
            EXPECT_EQ(queue.try_cancel({1, 7}).states, State::ObservationChanged);
            EXPECT_EQ(queue.try_cancel(queue.observe(1)).states, State::NotQueued);
            EXPECT_EQ(queue.try_cancel(queue.observe(2)).states, State::NotQueued);
            EXPECT_EQ(queue.resolve_creation(identity, Resolution::ConfirmedNotCreated).states, State::ObservationChanged);
            EXPECT_EQ(queue.resolve_creation(identity, Resolution::OutcomeUnknown).states, State::ObservationChanged);
            EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
        }
    }

    TEST(MatchQueueTest, ResolveNotCreatedRestoresOriginalOrderAcrossOutOfOrderCompletions)
    {
        MatchQueue queue;
        for (std::uint64_t player_id = 1; player_id <= 6; ++player_id)
        {
            ASSERT_EQ(queue.try_join(queue.observe(player_id), "token-" + std::to_string(player_id)).states, State::Queued);
        }
        const auto first_pair = queue.try_pair("request-1", "match-1");
        const auto second_pair = queue.try_pair("request-2", "match-2");
        ASSERT_TRUE(first_pair.creation);
        ASSERT_TRUE(second_pair.creation);
        ASSERT_EQ(queue.try_join(queue.observe(7), "token-7").states, State::Queued);
        EXPECT_EQ(queue.resolve_creation(*second_pair.creation, Resolution::ConfirmedNotCreated).states, State::Requeued);
        EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{3, 4, 5, 6, 7}));
        EXPECT_EQ(queue.resolve_creation(*first_pair.creation, Resolution::ConfirmedNotCreated).states, State::Requeued);
        EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{1, 2, 3, 4, 5, 6, 7}));
        for (std::uint64_t player_id = 1; player_id <= 7; ++player_id)
        {
            EXPECT_EQ(MatchQueueTestPeer::queue_order(queue, player_id), player_id);
            EXPECT_EQ(MatchQueueTestPeer::token(queue, player_id), "token-" + std::to_string(player_id));
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, player_id), player_id <= 4 ? 3U : 1U);
        }
        EXPECT_EQ(MatchQueueTestPeer::next_queue_order(queue), 8U);
        EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 0U);
        EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 0U);
        EXPECT_EQ(queue.try_cancel({1, 2}).states, State::ObservationChanged);
        EXPECT_EQ(queue.resolve_creation(*first_pair.creation, Resolution::ConfirmedNotCreated).states, State::ObservationChanged);
        EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
    }

    TEST(MatchQueueTest, ResolveUnknownKeepsReservationUntilConfirmed)
    {
        for (const auto terminal : {Resolution::ConfirmedCreated, Resolution::ConfirmedNotCreated})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, false);
            const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
            for (int retry = 0; retry < 2; ++retry)
            {
                expect_creation(queue.resolve_creation(identity, Resolution::OutcomeUnknown), State::OutcomeUnknown);
                expect_creation(queue.try_pair(identity.create_request_id, identity.match_id), State::OutcomeUnknown);
                expect_creation(queue.try_join(queue.observe(1), "new-token"), State::OutcomeUnknown);
                expect_creation(queue.try_cancel(queue.observe(2)), State::OutcomeUnknown);
                EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
                EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
                EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
                EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
                EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
            }
            expect_creation(queue.resolve_creation(identity, terminal), terminal == Resolution::ConfirmedCreated ? State::Assigned : State::Requeued);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 8U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 8U);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 0U);
            EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
        }
    }

    TEST(MatchQueueTest, ResolveRejectsInvalidAndStaleIdentitiesWithoutChangingReservation)
    {
        MatchQueue queue;
        MatchQueueTestPeer::seed_creation(queue, false);
        const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
        for (int change = 0; change < 9; ++change)
        {
            SCOPED_TRACE(change);
            auto changed = identity;
            switch (change)
            {
            case 0: changed.create_request_id.clear(); break;
            case 1: changed.match_id.clear(); break;
            case 2: changed.first_player_id = 0; break;
            case 3: changed.second_player_id = 0; break;
            case 4: changed.second_player_id = changed.first_player_id; break;
            case 5: changed.create_request_id = "other-request"; break;
            case 6: changed.match_id = "other-match"; break;
            case 7: changed.first_player_id = 3; break;
            case 8: changed.second_player_id = 3; break;
            }
            for (const auto resolution : {Resolution::ConfirmedCreated, Resolution::ConfirmedNotCreated, Resolution::OutcomeUnknown})
            {
                const auto result = queue.resolve_creation(changed, resolution);
                EXPECT_EQ(result.states, change < 5 ? State::InvalidArgument : State::ObservationChanged);
                EXPECT_FALSE(result.creation);
                expect_creation(queue.try_pair(identity.create_request_id, identity.match_id), State::Creating);
            }
        }
        EXPECT_EQ(queue.resolve_creation(identity, static_cast<Resolution>(99)).states, State::InvalidArgument);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
        EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
        EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
        EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
    }

    TEST(MatchQueueTest, ResolveRejectsBrokenCreationInvariantsWithoutMutation)
    {
        const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
        for (const bool outcome_unknown : {false, true})
        {
            for (std::size_t corruption = 0; corruption < 12; ++corruption)
            {
                SCOPED_TRACE(corruption);
                MatchQueue queue;
                MatchQueueTestPeer::seed_creation(queue, outcome_unknown);
                MatchQueueTestPeer::corrupt_pair_creation(queue, corruption);
                const auto waiting_before = MatchQueueTestPeer::waiting_players(queue);
                const auto links_before = MatchQueueTestPeer::player_creation_count(queue);
                for (const auto resolution : {Resolution::ConfirmedCreated, Resolution::ConfirmedNotCreated, Resolution::OutcomeUnknown})
                {
                    EXPECT_EQ(queue.resolve_creation(identity, resolution).states, State::InternalError);
                    EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), waiting_before);
                    EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), links_before);
                    EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
                    EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
                    EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
                }
            }
        }
    }

    TEST(MatchQueueTest, ResolveRejectsMissingRevisionAndInvalidRestoreInformation)
    {
        const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
        for (const std::uint64_t player_id : {1, 2})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, false);
            MatchQueueTestPeer::erase_revision(queue, player_id);
            for (const auto resolution : {Resolution::ConfirmedCreated, Resolution::ConfirmedNotCreated, Resolution::OutcomeUnknown})
            {
                EXPECT_EQ(queue.resolve_creation(identity, resolution).states, State::InternalError);
            }
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
            EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
        }
        for (int corruption = 0; corruption < 6; ++corruption)
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, false);
            MatchQueueTestPeer::corrupt_restore_information(queue, corruption);
            EXPECT_EQ(queue.resolve_creation(identity, Resolution::ConfirmedNotCreated).states, State::InternalError);
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
            EXPECT_EQ(MatchQueueTestPeer::waiting_index_size(queue), 0U);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
            EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
        }
    }

    TEST(MatchQueueTest, ResolveUsesReservedRevisionSpaceWithoutOverflow)
    {
        const auto maximum = std::numeric_limits<std::uint64_t>::max();
        for (const auto terminal : {Resolution::ConfirmedCreated, Resolution::ConfirmedNotCreated})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_waiting(queue, 1, "token-1", maximum - 2, 1);
            MatchQueueTestPeer::seed_waiting(queue, 2, "token-2", maximum - 2, 2);
            const auto paired = queue.try_pair("request-1", "match-1");
            ASSERT_TRUE(paired.creation);
            ASSERT_EQ(queue.resolve_creation(*paired.creation, Resolution::OutcomeUnknown).states, State::OutcomeUnknown);
            ASSERT_EQ(queue.resolve_creation(*paired.creation, terminal).states, terminal == Resolution::ConfirmedCreated ? State::Assigned : State::Requeued);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), maximum);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), maximum);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 0U);
            EXPECT_EQ(queue.resolve_creation(*paired.creation, terminal).states, State::ObservationChanged);
        }
        for (const std::uint64_t player_id : {1, 2})
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, false);
            MatchQueueTestPeer::set_revision(queue, player_id, maximum);
            EXPECT_EQ(queue.resolve_creation({std::string(128, 'r'), std::string(128, 'm'), 1, 2}, Resolution::ConfirmedNotCreated).states, State::InternalError);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, player_id), maximum);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
        }
    }

    TEST(MatchQueueTest, ResolveAllocationFailuresKeepReservationAndWaitingQueueIntact)
    {
        const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
        for (const auto resolution : {Resolution::ConfirmedCreated, Resolution::ConfirmedNotCreated, Resolution::OutcomeUnknown})
        {
            bool completed = false;
            int failures = 0;
            for (long fail_after = 0; fail_after < 64; ++fail_after)
            {
                SCOPED_TRACE(fail_after);
                MatchQueue queue;
                MatchQueueTestPeer::seed_creation(queue, false);
                for (std::uint64_t player_id = 3; player_id <= 14; ++player_id)
                {
                    MatchQueueTestPeer::seed_waiting(queue, player_id, "token-" + std::to_string(player_id), 1, player_id);
                }
                const auto waiting_before = MatchQueueTestPeer::waiting_players(queue);
                AllocationFailure::remaining = fail_after;
                const auto result = queue.resolve_creation(identity, resolution);
                AllocationFailure::remaining = -1;
                if (result.states != State::InternalError)
                {
                    const auto expected = resolution == Resolution::ConfirmedCreated ? State::Assigned : resolution == Resolution::ConfirmedNotCreated ? State::Requeued : State::OutcomeUnknown;
                    expect_creation(result, expected);
                    EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
                    if (resolution == Resolution::ConfirmedNotCreated)
                    {
                        EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}));
                        EXPECT_EQ(MatchQueueTestPeer::waiting_index_size(queue), 14U);
                    }
                    completed = true;
                    break;
                }
                ++failures;
                EXPECT_FALSE(result.creation);
                EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), waiting_before);
                EXPECT_EQ(MatchQueueTestPeer::waiting_index_size(queue), 12U);
                EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 7U);
                EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 7U);
                EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 1U);
                EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 2U);
                EXPECT_EQ(MatchQueueTestPeer::next_queue_order(queue), 15U);
                expect_creation(queue.try_pair(identity.create_request_id, identity.match_id), State::Creating);
                EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
            }
            EXPECT_TRUE(completed);
            EXPECT_GE(failures, resolution == Resolution::ConfirmedNotCreated ? 6 : 2);
        }
    }

    TEST(MatchQueueTest, ConcurrentResolutionsFinalizeOneCreationOnce)
    {
        for (int round = 0; round < 50; ++round)
        {
            MatchQueue queue;
            MatchQueueTestPeer::seed_creation(queue, false);
            const CreationIdentity identity{std::string(128, 'r'), std::string(128, 'm'), 1, 2};
            std::atomic<bool> start{false};
            State created = State::InternalError;
            State requeued = State::InternalError;
            auto resolve = [&](Resolution resolution, State &state)
            {
                while (!start.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                state = queue.resolve_creation(identity, resolution).states;
            };
            std::thread first(resolve, Resolution::ConfirmedCreated, std::ref(created));
            std::thread second(resolve, Resolution::ConfirmedNotCreated, std::ref(requeued));
            start.store(true, std::memory_order_release);
            first.join();
            second.join();
            EXPECT_TRUE((created == State::Assigned && requeued == State::ObservationChanged) || (created == State::ObservationChanged && requeued == State::Requeued));
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 1), 8U);
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 8U);
            EXPECT_EQ(MatchQueueTestPeer::creation_count(queue), 0U);
            EXPECT_EQ(MatchQueueTestPeer::player_creation_count(queue), 0U);
            EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), requeued == State::Requeued ? (std::vector<std::uint64_t>{1, 2}) : std::vector<std::uint64_t>{});
            EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
        }
    }

    TEST(MatchQueueTest, ConcurrentJoinUsesOneObservationOnce)
    {
        for (int round = 0; round < 100; ++round)
        {
            SCOPED_TRACE(round);
            MatchQueue queue;
            const QueueObservation observed = queue.observe(2);
            std::atomic<bool> start{false};
            State first = State::InternalError;
            State second = State::InternalError;
            auto join = [&](State &result)
            {
                while (!start.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                result = queue.try_join(observed, "token").states;
            };
            std::thread first_thread(join, std::ref(first));
            std::thread second_thread(join, std::ref(second));
            start.store(true, std::memory_order_release);
            first_thread.join();
            second_thread.join();

            EXPECT_TRUE((first == State::Queued && second == State::ObservationChanged) ||
                        (second == State::Queued && first == State::ObservationChanged));
            EXPECT_EQ(MatchQueueTestPeer::waiting_players(queue), (std::vector<std::uint64_t>{2}));
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 1U);
            EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
        }
    }

    TEST(MatchQueueTest, ConcurrentCancelRemovesPlayerOnce)
    {
        for (int round = 0; round < 100; ++round)
        {
            SCOPED_TRACE(round);
            MatchQueue queue;
            ASSERT_EQ(queue.try_join(queue.observe(2), "token").states, State::Queued);
            const QueueObservation observed = queue.observe(2);
            std::atomic<bool> start{false};
            State first = State::InternalError;
            State second = State::InternalError;
            auto cancel = [&](State &result)
            {
                while (!start.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                result = queue.try_cancel(observed).states;
            };
            std::thread first_thread(cancel, std::ref(first));
            std::thread second_thread(cancel, std::ref(second));
            start.store(true, std::memory_order_release);
            first_thread.join();
            second_thread.join();

            EXPECT_TRUE((first == State::Cancelled && second == State::ObservationChanged) ||
                        (second == State::Cancelled && first == State::ObservationChanged));
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(queue).empty());
            EXPECT_EQ(MatchQueueTestPeer::revision(queue, 2), 2U);
            EXPECT_TRUE(MatchQueueTestPeer::consistent(queue));
        }
    }

    TEST(MatchQueueTest, AllocationFailuresReturnInternalErrorWithoutPartialMutation)
    {
        const std::string long_token(128, 't');
        int failed_allocation_points = 0;
        bool eventually_joined = false;
        for (long fail_after = 0; fail_after < 32; ++fail_after)
        {
            MatchQueue new_join;
            AllocationFailure::remaining = fail_after;
            const State result = new_join.try_join({2, 0}, long_token).states;
            AllocationFailure::remaining = -1;
            if (result == State::Queued)
            {
                eventually_joined = true;
                EXPECT_EQ(MatchQueueTestPeer::waiting_players(new_join), (std::vector<std::uint64_t>{2}));
                EXPECT_EQ(MatchQueueTestPeer::revision(new_join, 2), 1U);
                EXPECT_EQ(MatchQueueTestPeer::next_queue_order(new_join), 2U);
                EXPECT_TRUE(MatchQueueTestPeer::consistent(new_join));
                break;
            }
            ++failed_allocation_points;
            EXPECT_EQ(result, State::InternalError);
            EXPECT_TRUE(MatchQueueTestPeer::waiting_players(new_join).empty());
            EXPECT_EQ(MatchQueueTestPeer::waiting_index_size(new_join), 0U);
            EXPECT_EQ(MatchQueueTestPeer::revision_size(new_join), 0U);
            EXPECT_EQ(MatchQueueTestPeer::next_queue_order(new_join), 1U);
            EXPECT_TRUE(MatchQueueTestPeer::consistent(new_join));
        }
        EXPECT_TRUE(eventually_joined);
        EXPECT_TRUE(failed_allocation_points >= 3);

        MatchQueue refresh;
        ASSERT_EQ(refresh.try_join(refresh.observe(2), "old-token").states, State::Queued);
        const QueueObservation before_refresh = refresh.observe(2);
        AllocationFailure::remaining = 0;
        EXPECT_EQ(refresh.try_join(before_refresh, long_token).states, State::InternalError);
        EXPECT_EQ(MatchQueueTestPeer::token(refresh, 2), "old-token");
        EXPECT_EQ(MatchQueueTestPeer::revision(refresh, 2), before_refresh.revision);

        MatchQueue creating_join;
        MatchQueueTestPeer::seed_creation(creating_join, false);
        AllocationFailure::remaining = 0;
        EXPECT_EQ(creating_join.try_join({2, 7}, "token").states, State::InternalError);
        EXPECT_EQ(MatchQueueTestPeer::creation_count(creating_join), 1U);

        MatchQueue creating_cancel;
        MatchQueueTestPeer::seed_creation(creating_cancel, false);
        AllocationFailure::remaining = 0;
        EXPECT_EQ(creating_cancel.try_cancel({2, 7}).states, State::InternalError);
        EXPECT_EQ(MatchQueueTestPeer::creation_count(creating_cancel), 1U);
    }
}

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
};

namespace
{
    using State = QueueOperationStates;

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

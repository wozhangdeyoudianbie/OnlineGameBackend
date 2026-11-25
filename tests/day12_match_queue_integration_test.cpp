#include "match_queue.h"
#include <gtest/gtest.h>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <new>
#include <string>
#include <thread>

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

namespace
{
using State = QueueOperationStates;

void join_player(MatchQueue &queue, std::uint64_t player_id, const std::string &token)
{
    ASSERT_EQ(queue.try_join(queue.observe(player_id), token).states, State::Queued);
}

void join_four(MatchQueue &queue)
{
    join_player(queue, 1, "token-A");
    join_player(queue, 2, "token-B");
    join_player(queue, 3, "token-C");
    join_player(queue, 4, "token-D");
}

QueueOperationResult pair_four(MatchQueue &queue, const std::string &request_id,
                               const std::string &match_id)
{
    QueueOperationResult result = queue.try_pair(request_id, match_id);
    EXPECT_EQ(result.states, State::Creating);
    EXPECT_TRUE(result.creation.has_value());
    if (result.creation)
    {
        EXPECT_EQ(result.creation->first_player_id, 1U);
        EXPECT_EQ(result.creation->second_player_id, 2U);
    }
    return result;
}

void expect_same_creation(const QueueOperationResult &result, State state,
                          const CreationIdentity &identity)
{
    ASSERT_EQ(result.states, state);
    ASSERT_TRUE(result.creation.has_value());
    EXPECT_EQ(result.creation->create_request_id, identity.create_request_id);
    EXPECT_EQ(result.creation->match_id, identity.match_id);
    EXPECT_EQ(result.creation->first_player_id, identity.first_player_id);
    EXPECT_EQ(result.creation->second_player_id, identity.second_player_id);
}

TEST(MatchQueueDay12IntegrationTest, InvalidAndInsufficientPairPreserveQueue)
{
    MatchQueue queue;
    EXPECT_EQ(queue.try_pair("", "match-1").states, State::InvalidArgument);
    EXPECT_EQ(queue.try_pair("request-1", "").states, State::InvalidArgument);
    EXPECT_EQ(queue.try_pair("request-1", "match-1").states, State::NotEnoughPlayers);

    join_player(queue, 1, "token-A");
    EXPECT_EQ(queue.try_pair("request-1", "match-1").states, State::NotEnoughPlayers);
    join_player(queue, 2, "token-B");

    const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
    ASSERT_TRUE(paired.creation.has_value());
    EXPECT_EQ(paired.creation->first_player_id, 1U);
    EXPECT_EQ(paired.creation->second_player_id, 2U);
}

TEST(MatchQueueDay12IntegrationTest, PairUsesFifoAndReplaysStableIdentity)
{
    MatchQueue queue;
    join_four(queue);
    const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
    ASSERT_TRUE(paired.creation.has_value());
    const CreationIdentity identity = *paired.creation;

    expect_same_creation(queue.try_pair("request-1", "match-1"), State::Creating, identity);
    EXPECT_EQ(queue.try_pair("request-1", "match-2").states, State::InvalidArgument);
    expect_same_creation(queue.try_join(queue.observe(1), "new-token"), State::Creating, identity);
    expect_same_creation(queue.try_cancel(queue.observe(2)), State::Creating, identity);

    const QueueOperationResult second = queue.try_pair("request-2", "match-2");
    ASSERT_EQ(second.states, State::Creating);
    ASSERT_TRUE(second.creation.has_value());
    EXPECT_EQ(second.creation->first_player_id, 3U);
    EXPECT_EQ(second.creation->second_player_id, 4U);
}

TEST(MatchQueueDay12IntegrationTest, OutcomeUnknownIsIdempotentAndRetainsOccupancy)
{
    MatchQueue queue;
    join_four(queue);
    const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
    ASSERT_TRUE(paired.creation.has_value());
    const CreationIdentity identity = *paired.creation;
    const std::uint64_t revision = queue.observe(1).revision;

    expect_same_creation(queue.resolve_creation(identity, CreationResolution::OutcomeUnknown),
                         State::OutcomeUnknown, identity);
    expect_same_creation(queue.resolve_creation(identity, CreationResolution::OutcomeUnknown),
                         State::OutcomeUnknown, identity);
    EXPECT_EQ(queue.observe(1).revision, revision);
    expect_same_creation(queue.try_join(queue.observe(1), "new-token"),
                         State::OutcomeUnknown, identity);
    expect_same_creation(queue.try_cancel(queue.observe(2)), State::OutcomeUnknown, identity);
}

TEST(MatchQueueDay12IntegrationTest, ConfirmedCreatedClearsOnlyLocalCreationOccupancy)
{
    MatchQueue queue;
    join_four(queue);
    const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
    ASSERT_TRUE(paired.creation.has_value());
    const CreationIdentity identity = *paired.creation;

    expect_same_creation(queue.resolve_creation(identity, CreationResolution::ConfirmedCreated),
                         State::Assigned, identity);
    EXPECT_EQ(queue.resolve_creation(identity, CreationResolution::ConfirmedCreated).states,
              State::ObservationChanged);

    const QueueOperationResult remaining = queue.try_pair("request-2", "match-2");
    ASSERT_EQ(remaining.states, State::Creating);
    ASSERT_TRUE(remaining.creation.has_value());
    EXPECT_EQ(remaining.creation->first_player_id, 3U);
    EXPECT_EQ(remaining.creation->second_player_id, 4U);

    EXPECT_EQ(queue.try_join(queue.observe(1), "token-A2").states, State::Queued);
}

TEST(MatchQueueDay12IntegrationTest, ConfirmedNotCreatedRestoresOriginalFifoOrder)
{
    MatchQueue queue;
    join_four(queue);
    const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
    ASSERT_TRUE(paired.creation.has_value());
    const CreationIdentity identity = *paired.creation;

    expect_same_creation(queue.resolve_creation(identity, CreationResolution::ConfirmedNotCreated),
                         State::Requeued, identity);

    const QueueOperationResult paired_again = queue.try_pair("request-2", "match-2");
    ASSERT_EQ(paired_again.states, State::Creating);
    ASSERT_TRUE(paired_again.creation.has_value());
    EXPECT_EQ(paired_again.creation->first_player_id, 1U);
    EXPECT_EQ(paired_again.creation->second_player_id, 2U);
}

TEST(MatchQueueDay12IntegrationTest, StaleResolutionCannotReleasePlayers)
{
    MatchQueue queue;
    join_four(queue);
    const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
    ASSERT_TRUE(paired.creation.has_value());
    const CreationIdentity identity = *paired.creation;
    CreationIdentity stale = identity;
    stale.second_player_id = 99;

    EXPECT_EQ(queue.resolve_creation(stale, CreationResolution::ConfirmedCreated).states,
              State::ObservationChanged);
    expect_same_creation(queue.try_cancel(queue.observe(1)), State::Creating, identity);
    expect_same_creation(queue.resolve_creation(identity, CreationResolution::ConfirmedCreated),
                         State::Assigned, identity);
}

TEST(MatchQueueDay12IntegrationTest, PairAllocationFailuresAreRetryableWithoutPartialMutation)
{
    const std::string request_id(96, 'r');
    const std::string match_id(96, 'm');
    int failed_points = 0;
    bool eventually_succeeded = false;

    for (long fail_after = 0; fail_after < 64; ++fail_after)
    {
        MatchQueue queue;
        join_four(queue);
        AllocationFailure::remaining = fail_after;
        const State state = queue.try_pair(request_id, match_id).states;
        AllocationFailure::remaining = -1;
        if (state == State::Creating)
        {
            eventually_succeeded = true;
            break;
        }

        ++failed_points;
        ASSERT_EQ(state, State::InternalError);
        const QueueOperationResult retry = queue.try_pair(request_id, match_id);
        ASSERT_EQ(retry.states, State::Creating);
        ASSERT_TRUE(retry.creation.has_value());
        EXPECT_EQ(retry.creation->first_player_id, 1U);
        EXPECT_EQ(retry.creation->second_player_id, 2U);
    }

    EXPECT_TRUE(eventually_succeeded);
    EXPECT_TRUE(failed_points > 0);
}

TEST(MatchQueueDay12IntegrationTest, RestoreAllocationFailuresRetainRecoverableOccupancy)
{
    int failed_points = 0;
    bool eventually_succeeded = false;

    for (long fail_after = 0; fail_after < 64; ++fail_after)
    {
        MatchQueue queue;
        join_four(queue);
        const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
        ASSERT_TRUE(paired.creation.has_value());
        const CreationIdentity identity = *paired.creation;

        AllocationFailure::remaining = fail_after;
        const State state = queue.resolve_creation(identity, CreationResolution::ConfirmedNotCreated).states;
        AllocationFailure::remaining = -1;
        if (state == State::Requeued)
        {
            eventually_succeeded = true;
        }
        else
        {
            ++failed_points;
            ASSERT_EQ(state, State::InternalError);
            expect_same_creation(queue.resolve_creation(identity, CreationResolution::ConfirmedNotCreated),
                                 State::Requeued, identity);
        }

        const QueueOperationResult retry_pair = queue.try_pair("request-2", "match-2");
        ASSERT_EQ(retry_pair.states, State::Creating);
        ASSERT_TRUE(retry_pair.creation.has_value());
        EXPECT_EQ(retry_pair.creation->first_player_id, 1U);
        EXPECT_EQ(retry_pair.creation->second_player_id, 2U);
        if (eventually_succeeded)
        {
            break;
        }
    }

    EXPECT_TRUE(eventually_succeeded);
    EXPECT_TRUE(failed_points > 0);
}

TEST(MatchQueueDay12IntegrationTest, ConcurrentTerminalResolutionRunsExactlyOnce)
{
    for (int round = 0; round < 100; ++round)
    {
        SCOPED_TRACE(round);
        MatchQueue queue;
        join_four(queue);
        const QueueOperationResult paired = pair_four(queue, "request-1", "match-1");
        ASSERT_TRUE(paired.creation.has_value());
        const CreationIdentity identity = *paired.creation;
        std::atomic<bool> start{false};
        State first = State::InternalError;
        State second = State::InternalError;

        auto resolve = [&](State &state)
        {
            while (!start.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            state = queue.resolve_creation(identity, CreationResolution::ConfirmedNotCreated).states;
        };

        std::thread first_thread(resolve, std::ref(first));
        std::thread second_thread(resolve, std::ref(second));
        start.store(true, std::memory_order_release);
        first_thread.join();
        second_thread.join();

        EXPECT_TRUE((first == State::Requeued && second == State::ObservationChanged) ||
                    (second == State::Requeued && first == State::ObservationChanged));

        const QueueOperationResult next = queue.try_pair("request-2", "match-2");
        ASSERT_EQ(next.states, State::Creating);
        ASSERT_TRUE(next.creation.has_value());
        EXPECT_EQ(next.creation->first_player_id, 1U);
        EXPECT_EQ(next.creation->second_player_id, 2U);
    }
}
}

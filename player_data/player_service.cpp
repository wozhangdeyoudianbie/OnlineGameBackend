#include "player_service.h"
#include <utility>

PlayerService::PlayerService(SessionService &sessions, PlayerRepository &players,
                             SettlementRepository &settlements, SummaryCache &cache) noexcept
    : sessions_(sessions), players_(players), settlements_(settlements), cache_(cache)
{
}

SummaryQueryResult PlayerService::get_player_summary(std::uint64_t player_id, const std::string &token)
{
    if (player_id == 0 || token.empty())
    {
        return {SummaryQueryStates::InvalidArgument, std::nullopt, "玩家 ID 不能为 0，会话令牌不能为空"};
    }
    SessionResult session_result = sessions_.validate_session(player_id, token);
    if (session_result.states == SessionStates::InvalidArgument)
    {
        return {SummaryQueryStates::InvalidArgument, std::nullopt, session_result.message};
    }
    if (session_result.states == SessionStates::InvalidSession)
    {
        return {SummaryQueryStates::InvalidSession, std::nullopt, session_result.message};
    }
    if (session_result.states == SessionStates::Unavailable)
    {
        return {SummaryQueryStates::Unavailable, std::nullopt, session_result.message};
    }
    if (session_result.states != SessionStates::Success)
    {
        return {SummaryQueryStates::StorageError, std::nullopt, session_result.message};
    }
    SummaryCacheResult cache_result = cache_.get_summary(player_id);
    if (cache_result.states == SummaryCacheStates::Success && cache_result.summary && cache_result.summary->player_id == player_id)
    {
        return {SummaryQueryStates::Success, std::move(cache_result.summary), ""};
    }
    if (cache_result.states == SummaryCacheStates::InvalidArgument)
    {
        return {SummaryQueryStates::InternalError, std::nullopt, "摘要缓存拒绝了已验证的玩家 ID"};
    }
    PlayerSummaryResult player_result = players_.get_player_summary(player_id);
    if (player_result.state == RepositoryStates::NotFound)
    {
        return {SummaryQueryStates::PlayerNotFound, std::nullopt, "玩家不存在"};
    }
    if (player_result.state == RepositoryStates::ConnectionError)
    {
        return {SummaryQueryStates::Unavailable, std::nullopt, player_result.error.message};
    }
    if (player_result.state != RepositoryStates::Success)
    {
        return {SummaryQueryStates::StorageError, std::nullopt, player_result.error.message};
    }
    if (!player_result.summary || player_result.summary->player_id != player_id)
    {
        return {SummaryQueryStates::InternalError, std::nullopt, "数据库查询成功但未返回对应玩家的摘要"};
    }
    SummaryCacheResult new_result = cache_.put_summary(*player_result.summary, cache_ttl_ms_);
    if (new_result.states != SummaryCacheStates::Success)
    {
        return {SummaryQueryStates::Success, std::move(player_result.summary), "摘要查询成功，缓存回填未确认成功：" + new_result.message};
    }
    return {SummaryQueryStates::Success, std::move(player_result.summary), ""};
}

SettlementServiceResult PlayerService::report_match_result(const ReportMatchResultRequest &request,
                                                          SettlementFaultPoint fault_point)
{
    SettlementServiceResult result{settlements_.report_match_result(request, fault_point), std::nullopt, std::nullopt};
    const auto &settlement = result.settlement_result;
    if ((settlement.state == SettlementStates::Success || settlement.state == SettlementStates::Replayed)
        && settlement.settlement)
    {
        result.winner_cache_result = cache_.invalidate_summary(settlement.settlement->winner_player_id);
        result.loser_cache_result = cache_.invalidate_summary(settlement.settlement->loser_player_id);
    }
    else if (settlement.state == SettlementStates::CommitOutcomeUnknown)
    {
        // 请求已经过仓储校验，数据库可能已提交；保守失效但继续保留不确定状态。
        result.winner_cache_result = cache_.invalidate_summary(request.winner_player_id);
        result.loser_cache_result = cache_.invalidate_summary(request.loser_player_id);
    }
    return result;
}

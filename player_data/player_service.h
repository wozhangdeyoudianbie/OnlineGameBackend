#pragma once
#include "player_data/session_service.h"
#include "storage/mysql/player_repository.h"
#include "storage/mysql/settlement_repository.h"
#include "storage/redis/summary_cache.h"
#include <cstdint>
#include <optional>
#include <string>

enum class SummaryQueryStates
{
    Success,
    InvalidArgument,
    InvalidSession,
    PlayerNotFound,
    Unavailable,
    StorageError,
    InternalError
};

struct SummaryQueryResult
{
    SummaryQueryStates states{SummaryQueryStates::InternalError};
    std::optional<PlayerSummary> summary;
    std::string message;
};

struct SettlementServiceResult
{
    ReportMatchResultResult settlement_result;
    std::optional<SummaryCacheResult> winner_cache_result;
    std::optional<SummaryCacheResult> loser_cache_result;
};

class PlayerService final
{
public:
    // 保存依赖引用，不接管其所有权。
    PlayerService(SessionService &sessions, PlayerRepository &players,
                  SettlementRepository &settlements, SummaryCache &cache) noexcept;

    // 验证会话后查询玩家摘要。
    SummaryQueryResult get_player_summary(std::uint64_t player_id, const std::string &token);

    // 供可信服务端入口调用；缓存失效结果不改变数据库结算结果。
    SettlementServiceResult report_match_result(const ReportMatchResultRequest &request,
                                               SettlementFaultPoint fault_point = SettlementFaultPoint::None);
private:
    SessionService &sessions_;
    PlayerRepository &players_;
    SettlementRepository &settlements_;
    SummaryCache &cache_;
    std::int64_t cache_ttl_ms_{30000};
};

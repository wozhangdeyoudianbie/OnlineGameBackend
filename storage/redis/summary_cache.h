#pragma once

#include "storage/player_types.h"
#include "redis_client.h"
#include <cstdint>
#include <optional>
#include <string>

enum class SummaryCacheStates
{
    Success,
    Miss,
    InvalidArgument,
    Unavailable,
    StorageError,
    InvalidData
};

struct SummaryCacheResult
{
    SummaryCacheStates states{SummaryCacheStates::StorageError};
    std::optional<PlayerSummary> summary;
    std::string message;
};

class SummaryCache final
{
public:
    // 保存 Redis 客户端引用，不接管其所有权。
    explicit SummaryCache(RedisClient &redis) noexcept;

    // 读取摘要；不存在返回 Miss，内容无法解析返回 InvalidData。
    SummaryCacheResult get_summary(std::uint64_t player_id);

    // 保存完整摘要，并在同一条 Redis 命令中设置有效期。
    SummaryCacheResult put_summary(const PlayerSummary &summary, std::int64_t ttl_ms);

    // 删除摘要；对应键已经不存在，也视为成功。
    SummaryCacheResult invalidate_summary(std::uint64_t player_id);
private:
    RedisClient &redis_;
};

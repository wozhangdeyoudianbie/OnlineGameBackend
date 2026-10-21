#pragma once

#include <cstdint>
#include <optional>
#include <string>

// MySQL 仓储与 Redis 缓存共享的玩家摘要，不依赖存储客户端。
struct PlayerSummary
{
    std::uint64_t player_id{0};
    std::string created_at;
    std::optional<std::string> active_match_id;
};

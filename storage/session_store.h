#pragma once
#include "redis_client.h"
#include <cstdint>
#include <string>

enum class SessionStates
{
    Success,
    InvalidArgument,
    InvalidSession,
    Unavailable,
    StorageError
};

struct SessionResult
{
    SessionStates states{SessionStates::StorageError};
    std::string message;
};

class SessionStore final
{
public:
    // 保存 Redis 客户端引用，不接管其所有权。
    explicit SessionStore(RedisClient &redis) noexcept;

    // 原子替换玩家会话并设置毫秒级有效期。
    SessionResult replace_session(std::uint64_t player_id, const std::string &token, std::int64_t ttl_ms);

    // 读取并校验玩家当前会话 token。
    SessionResult validate_session(std::uint64_t player_id, const std::string &token);

    // 仅在 token 匹配时原子续期玩家会话。
    SessionResult renew_session(std::uint64_t player_id, const std::string &token, std::int64_t ttl_ms);
private:
    // 生成玩家会话使用的 Redis 键。
    std::string session_key(std::uint64_t player_id) const;
    RedisClient &redis_;
};

#include "session_store.h"

// 保存 Redis 客户端引用，不接管其所有权。
SessionStore::SessionStore(RedisClient &redis) noexcept : redis_(redis)
{
}

// 生成玩家会话使用的 Redis 键。
std::string SessionStore::session_key(std::uint64_t player_id) const
{
    return "p2:session:player:" + std::to_string(player_id);
}

// 原子替换玩家会话并设置毫秒级有效期。
SessionResult SessionStore::replace_session(std::uint64_t player_id, const std::string &token, std::int64_t ttl_ms)
{
    if (token.empty() || ttl_ms <= 0)
    {
        return {SessionStates::InvalidArgument, "token 不能为空，ttl_ms 必须大于 0"};
    }
    RedisCommandResult result = redis_.command({"SET", session_key(player_id), token, "PX", std::to_string(ttl_ms)});
    if (result.states == RedisCommandStates::Unavailable)
    {
        return {SessionStates::Unavailable, result.message};
    }
    if (result.states != RedisCommandStates::Ok)
    {
        return {SessionStates::StorageError, result.message};
    }
    if (!result.reply || result.reply->type != REDIS_REPLY_STATUS || result.reply->str == nullptr || std::string(result.reply->str, result.reply->len) != "OK")
    {
        return {SessionStates::StorageError, "SET 返回了非预期的回复"};
    }
    return {SessionStates::Success, {}};
}

// 读取并校验玩家当前会话 token。
SessionResult SessionStore::validate_session(std::uint64_t player_id, const std::string &token)
{
    if (token.empty())
    {
        return {SessionStates::InvalidArgument, "token 不能为空"};
    }
    RedisCommandResult result = redis_.command({"GET", session_key(player_id)});
    if (result.states == RedisCommandStates::Unavailable)
    {
        return {SessionStates::Unavailable, result.message};
    }
    if (result.states != RedisCommandStates::Ok)
    {
        return {SessionStates::StorageError, result.message};
    }
    if (!result.reply)
    {
        return {SessionStates::StorageError, result.message};
    }
    if (result.reply->type == REDIS_REPLY_NIL)
    {
        return {SessionStates::InvalidSession, result.message};
    }
    if (result.reply->type != REDIS_REPLY_STRING || !result.reply->str)
    {
        return {SessionStates::StorageError, result.message};
    }
    if (std::string(result.reply->str, result.reply->len) != token)
    {
        return {SessionStates::InvalidSession, "token 不匹配"};
    }
    return {SessionStates::Success, ""};
}

// 仅在 token 匹配时原子续期玩家会话。
SessionResult SessionStore::renew_session(std::uint64_t player_id, const std::string &token, std::int64_t ttl_ms)
{
    if (token.empty() || ttl_ms <= 0)
    {
        return {SessionStates::InvalidArgument, "token 不能为空，ttl_ms 必须大于 0"};
    }
    const std::string script = R"(
if redis.call('GET', KEYS[1]) ~= ARGV[1] then
    return 0
end
return redis.call('PEXPIRE', KEYS[1], ARGV[2])
)";
    RedisCommandResult result = redis_.command({"EVAL", script, "1", session_key(player_id), token, std::to_string(ttl_ms)});
    if (result.states == RedisCommandStates::Unavailable)
    {
        return {SessionStates::Unavailable, result.message};
    }
    if (result.states != RedisCommandStates::Ok)
    {
        return {SessionStates::StorageError, result.message};
    }
    if (!result.reply || result.reply->type != REDIS_REPLY_INTEGER)
    {
        return {SessionStates::StorageError, "续期脚本返回了非预期的回复"};
    }
    if (result.reply->integer == 0)
    {
        return {SessionStates::InvalidSession, "会话不存在、已过期或 token 不匹配"};
    }
    if (result.reply->integer != 1)
    {
        return {SessionStates::StorageError, "续期脚本返回了非预期的整数"};
    }
    return {SessionStates::Success, ""};
}

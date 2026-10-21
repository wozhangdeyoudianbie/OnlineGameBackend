#include "summary_cache.h"
#include <charconv>
#include <string_view>
#include <utility>

namespace
{
    std::string summary_key(std::uint64_t player_id)
    {
        return "p2:summary:" + std::to_string(player_id);
    }

    std::string encode_field(const std::string &value)
    {
        return std::to_string(value.size()) + ":" + value;
    }

    // 版本号与长度前缀使时间字符串及二进制比赛 ID 都能无损往返。
    std::string encode_summary(const PlayerSummary &summary)
    {
        std::string value = "v1:" + std::to_string(summary.player_id) + ":" + encode_field(summary.created_at);
        value += summary.active_match_id ? "1:" + encode_field(*summary.active_match_id) : "0:";
        return value;
    }

    bool read_number(std::string_view &value, std::uint64_t &number)
    {
        const auto separator = value.find(':');
        if (separator == std::string_view::npos || separator == 0)
        {
            return false;
        }
        const char *end = value.data() + separator;
        const auto parsed = std::from_chars(value.data(), end, number);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
        {
            return false;
        }
        value.remove_prefix(separator + 1);
        return true;
    }

    bool read_field(std::string_view &value, std::string &field)
    {
        std::uint64_t length = 0;
        if (!read_number(value, length) || length > value.size())
        {
            return false;
        }
        field.assign(value.data(), static_cast<std::size_t>(length));
        value.remove_prefix(static_cast<std::size_t>(length));
        return true;
    }

    bool decode_summary(const std::string &encoded, PlayerSummary &summary, std::string &message)
    {
        std::string_view value(encoded);
        if (value.substr(0, 3) != "v1:")
        {
            message = "摘要缓存编码版本无效";
            return false;
        }
        value.remove_prefix(3);
        std::uint64_t has_match = 0;
        if (!read_number(value, summary.player_id) || summary.player_id == 0
            || !read_field(value, summary.created_at) || !read_number(value, has_match)
            || has_match > 1)
        {
            message = "摘要缓存字段无效";
            return false;
        }
        if (has_match == 1)
        {
            std::string match_id;
            if (!read_field(value, match_id))
            {
                message = "摘要缓存比赛 ID 长度无效";
                return false;
            }
            summary.active_match_id = std::move(match_id);
        }
        if (!value.empty())
        {
            message = "摘要缓存含有多余内容";
            return false;
        }
        return true;
    }
}

SummaryCache::SummaryCache(RedisClient &redis) noexcept : redis_(redis)
{
}

SummaryCacheResult SummaryCache::put_summary(const PlayerSummary &summary, std::int64_t ttl_ms)
{
    if (summary.player_id == 0 || ttl_ms <= 0)
    {
        return {SummaryCacheStates::InvalidArgument, std::nullopt, "玩家 ID 和缓存有效期必须大于 0"};
    }
    const std::string key = summary_key(summary.player_id);
    const std::string value = encode_summary(summary);
    RedisCommandResult result = redis_.command({"SET", key, value, "PX", std::to_string(ttl_ms)});
    if (result.states == RedisCommandStates::Unavailable)
    {
        return {SummaryCacheStates::Unavailable, std::nullopt, result.message};
    }
    if (result.states != RedisCommandStates::Ok)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, result.message};
    }
    const redisReply *reply = result.reply.get();
    if (reply == nullptr || reply->type != REDIS_REPLY_STATUS || reply->str == nullptr)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, "写入摘要缓存时 Redis 回复类型异常"};
    }
    if (std::string(reply->str, reply->len) != "OK")
    {
        return {SummaryCacheStates::StorageError, std::nullopt, "写入摘要缓存时 Redis 未返回 OK"};
    }
    return {SummaryCacheStates::Success, std::nullopt, ""};
}

SummaryCacheResult SummaryCache::get_summary(std::uint64_t player_id)
{
    if (!player_id)
    {
        return {SummaryCacheStates::InvalidArgument, std::nullopt, "玩家 ID 不存在"};
    }
    RedisCommandResult result = redis_.command({"GET", summary_key(player_id)});
    if (result.states == RedisCommandStates::Unavailable)
    {
        return {SummaryCacheStates::Unavailable, std::nullopt, result.message};
    }
    if (result.states != RedisCommandStates::Ok)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, result.message};
    }
    const redisReply *reply = result.reply.get();
    if (!reply)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, "读取摘要缓存时 Redis 回复为空"};
    }
    if (reply->type == REDIS_REPLY_NIL)
    {
        return {SummaryCacheStates::Miss, std::nullopt, ""};
    }
    if (reply->type != REDIS_REPLY_STRING || reply->str == nullptr)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, "读取摘要缓存时 Redis 回复类型异常"};
    }
    PlayerSummary summary;
    std::string message;
    const std::string value(reply->str, reply->len);
    if (!decode_summary(value, summary, message))
    {
        return {SummaryCacheStates::InvalidData, std::nullopt, message};
    }
    if (summary.player_id != player_id)
    {
        return {SummaryCacheStates::InvalidData, std::nullopt, "摘要缓存中的玩家 ID 与请求不一致"};
    }
    return {SummaryCacheStates::Success, std::move(summary), ""};
}

SummaryCacheResult SummaryCache::invalidate_summary(std::uint64_t player_id)
{
    if (player_id == 0)
    {
        return {SummaryCacheStates::InvalidArgument, std::nullopt, "玩家 ID 必须大于 0"};
    }
    RedisCommandResult result = redis_.command({"DEL", summary_key(player_id)});
    if (result.states == RedisCommandStates::Unavailable)
    {
        return {SummaryCacheStates::Unavailable, std::nullopt, result.message};
    }
    if (result.states != RedisCommandStates::Ok)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, result.message};
    }
    const redisReply *reply = result.reply.get();
    if (reply == nullptr || reply->type != REDIS_REPLY_INTEGER)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, "删除摘要缓存时 Redis 回复类型异常"};
    }
    if (reply->integer != 0 && reply->integer != 1)
    {
        return {SummaryCacheStates::StorageError, std::nullopt, "删除单个摘要缓存时 Redis 出现了异常数量"};
    }
    return {SummaryCacheStates::Success, std::nullopt, ""};
}

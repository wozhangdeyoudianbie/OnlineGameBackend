#pragma once

#include <hiredis/hiredis.h>
#include <sys/time.h>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

struct RedisContextDeleter
{
    // 释放 hiredis 连接上下文。
    void operator()(redisContext *context) const
    {
        if (context != nullptr)
        {
            redisFree(context);
        }
    }
};

struct RedisReplyDeleter
{
    // 释放 hiredis 命令回复。
    void operator()(redisReply *reply) const
    {
        if (reply != nullptr)
        {
            freeReplyObject(reply);
        }
    }
};

using RedisContextPtr = std::unique_ptr<redisContext, RedisContextDeleter>;
using RedisReplyPtr = std::unique_ptr<redisReply, RedisReplyDeleter>;

enum class RedisCommandStates
{
    Ok,
    InvalidArgument,
    RedisError,
    Unavailable
};

struct RedisCommandResult
{
    RedisCommandStates states;
    RedisReplyPtr reply;
    std::string message;
};

class RedisClient
{
public:
    // 建立 Redis 连接并设置命令超时。
    RedisClient(const std::string &host, int port, timeval timeout);

    // 返回 Redis 连接是否可用。
    bool ready() const;

    // 返回最近一次连接级错误信息。
    const std::string &error_message() const;

    // 以二进制安全参数执行 Redis 命令并归类结果。
    RedisCommandResult command(const std::vector<std::string> &arguments);
private:
    RedisContextPtr context_;
    std::string error_message_;
};

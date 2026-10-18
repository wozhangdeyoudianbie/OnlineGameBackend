#include "session_service.h"
#include <array>
#include <cerrno>
#include <cstring>
#include <sys/random.h>

// 保存玩家仓储和会话存储引用，不接管其所有权。
SessionService::SessionService(PlayerRepository &players, SessionStore &sessions) noexcept : players_(players), sessions_(sessions)
{
}

// 从系统随机源生成 256 位十六进制会话 token。
bool SessionService::generate_token(std::string &token, std::string &message)
{
    token.clear();
    message.clear();
    std::array<unsigned char, 32> bytes{};
    std::size_t offset = 0;
    while (offset < bytes.size())
    {
        const ssize_t count = ::getrandom(bytes.data() + offset, bytes.size() - offset, GRND_NONBLOCK);
        if (count < 0)
        {
            const int error_code = errno;
            if (error_code == EINTR)
            {
                continue;
            }
            message = "生成会话 token 失败：";
            message += std::strerror(error_code);
            return false;
        }
        if (count == 0)
        {
            message = "生成会话 token 失败：随机源未返回数据";
            return false;
        }
        offset += static_cast<std::size_t>(count);
    }
    constexpr char hex_digits[] = "0123456789abcdef";
    token.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes)
    {
        token.push_back(hex_digits[byte >> 4]);
        token.push_back(hex_digits[byte & 0x0F]);
    }
    return true;
}

// 委托会话存储校验玩家 token。
SessionResult SessionService::validate_session(std::uint64_t player_id, const std::string &token)
{
    return sessions_.validate_session(player_id, token);
}

// 委托会话存储续期有效的玩家 token。
SessionResult SessionService::renew_session(std::uint64_t player_id, const std::string &token, std::int64_t ttl_ms)
{
    return sessions_.renew_session(player_id, token, ttl_ms);
}

// 校验玩家后生成并保存新的会话 token。
OpenSessionResult SessionService::open_session(std::uint64_t player_id, std::int64_t ttl_ms)
{
    if (ttl_ms <= 0)
    {
        return {OpenSessionStates::InvalidArgument, "", 0, "ttl_ms 必须大于 0"};
    }

    PlayerSummaryResult player_result = players_.get_player_summary(player_id);
    if (player_result.state == RepositoryStates::NotFound)
    {
        return {OpenSessionStates::PlayerNotFound, "", 0, "玩家不存在"};
    }
    if (player_result.state == RepositoryStates::ConnectionError)
    {
        return {OpenSessionStates::Unavailable, "", 0, player_result.error.message};
    }
    if (player_result.state != RepositoryStates::Success)
    {
        return {OpenSessionStates::StorageError, "", 0, player_result.error.message};
    }
    if (!player_result.summary)
    {
        return {OpenSessionStates::StorageError, "", 0, "玩家查询成功但未返回玩家概要"};
    }
    std::string token;
    std::string message;
    if (!generate_token(token, message))
    {
        return {OpenSessionStates::InternalError, "", 0, message};
    }
    SessionResult session_result = sessions_.replace_session(player_id, token, ttl_ms);
    const auto &[states, store_message] = session_result;
    if (states == SessionStates::Unavailable)
    {
        return {OpenSessionStates::Unavailable, "", 0, store_message};
    }
    if (states != SessionStates::Success)
    {
        return {OpenSessionStates::StorageError, "", 0, store_message};
    }
    return {OpenSessionStates::Success, token, ttl_ms, ""};
}

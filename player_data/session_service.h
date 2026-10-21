#pragma once

#include "storage/mysql/player_repository.h"
#include "storage/redis/session_store.h"
#include <cstdint>
#include <string>

enum class OpenSessionStates
{
    Success,
    InvalidArgument,
    PlayerNotFound,
    Unavailable,
    StorageError,
    InternalError
};

struct OpenSessionResult
{
    OpenSessionStates states{OpenSessionStates::InternalError};
    std::string token;
    std::int64_t ttl_ms{0};
    std::string message;
};

class SessionService final
{
public:
    // 保存玩家仓储和会话存储引用，不接管其所有权。
    SessionService(PlayerRepository &players, SessionStore &sessions) noexcept;

    // 校验玩家后生成并保存新的会话 token。
    OpenSessionResult open_session(std::uint64_t player_id, std::int64_t ttl_ms);

    // 委托会话存储校验玩家 token。
    SessionResult validate_session(std::uint64_t player_id, const std::string &token);

    // 委托会话存储续期有效的玩家 token。
    SessionResult renew_session(std::uint64_t player_id, const std::string &token, std::int64_t ttl_ms);
private:
    // 从系统随机源生成 256 位十六进制会话 token。
    static bool generate_token(std::string &token, std::string &message);
    PlayerRepository &players_;
    SessionStore &sessions_;
};

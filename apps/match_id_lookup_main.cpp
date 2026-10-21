#include <mysql.h>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace
{
    constexpr const char *kDatabaseHost = "127.0.0.1";
    constexpr const char *kDatabaseUser = "p2";
    constexpr const char *kDefaultDatabaseName = "online_game_backend";
    constexpr unsigned int kDatabasePort = 13306U;
    constexpr const char *kLookupSql = "SELECT create_request_id, state FROM matches WHERE match_id = ?";

    // 关闭预处理语句；失败时输出连接错误。
    bool close_statement(MYSQL *connection, MYSQL_STMT *statement)
    {
        if (mysql_stmt_close(statement) == 0)
        {
            return true;
        }
        std::cerr << "[错误] 关闭 MySQL预处理语句失败：" << mysql_error(connection) << '\n';
        return false;
    }

    // 输出语句错误并关闭预处理语句。
    int statement_failure(MYSQL *connection, MYSQL_STMT *statement, const char *operation)
    {
        std::cerr << "[错误] " << operation << "失败：" << mysql_stmt_error(statement) << '\n';
        close_statement(connection, statement);
        return 1;
    }

    // 按比赛 ID 查询创建请求 ID 与比赛状态。
    int lookup_match_by_id(MYSQL *connection, const std::string &match_id)
    {
        MYSQL_STMT *statement = mysql_stmt_init(connection);
        if (statement == nullptr)
        {
            std::cerr << "[错误] 初始化MySQL预处理语句失败：" << mysql_error(connection) << '\n';
            return 1;
        }
        if (mysql_stmt_prepare(statement, kLookupSql, static_cast<unsigned long>(std::strlen(kLookupSql))) != 0)
        {
            return statement_failure(connection, statement, "准备预处理语句");
        }
        std::string request_storage = match_id;
        unsigned long request_length = static_cast<unsigned long>(request_storage.size());
        MYSQL_BIND parameter_bind[1]{};
        parameter_bind[0].buffer_type = MYSQL_TYPE_STRING;
        parameter_bind[0].buffer = request_storage.data();
        parameter_bind[0].buffer_length = request_length;
        parameter_bind[0].length = &request_length;
        if (mysql_stmt_bind_param(statement, parameter_bind) != 0)
        {
            return statement_failure(connection, statement, "绑定查询参数");
        }
        if (mysql_stmt_execute(statement) != 0)
        {
            return statement_failure(connection, statement, "执行查询");
        }
        std::array<char, 64> create_request_id{};
        unsigned long create_request_id_length = 0;
        bool create_request_id_is_null = false;
        bool create_request_id_error = false;
        unsigned char state = 0;
        bool state_is_null = false;
        bool state_error = false;
        MYSQL_BIND result_bind[2]{};
        result_bind[0].buffer_type = MYSQL_TYPE_STRING;
        result_bind[0].buffer = create_request_id.data();
        result_bind[0].buffer_length = static_cast<unsigned long>(create_request_id.size());
        result_bind[0].length = &create_request_id_length;
        result_bind[0].is_null = &create_request_id_is_null;
        result_bind[0].error = &create_request_id_error;
        result_bind[1].buffer_type = MYSQL_TYPE_TINY;
        result_bind[1].buffer = &state;
        result_bind[1].is_unsigned = true;
        result_bind[1].is_null = &state_is_null;
        result_bind[1].error = &state_error;
        if (mysql_stmt_bind_result(statement, result_bind) != 0)
        {
            return statement_failure(connection, statement, "绑定查询结果");
        }
        const int fetch_status = mysql_stmt_fetch(statement);
        int result = 0;
        if (fetch_status == MYSQL_NO_DATA)
        {
            std::cout << "[未找到] 比赛 ID=" << match_id << '\n';
        }
        else if (fetch_status == MYSQL_DATA_TRUNCATED)
        {
            std::cerr << "[错误] MySQL返回的数据被截断\n";
            result = 1;
        }
        else if (fetch_status != 0)
        {
            return statement_failure(connection, statement, "读取查询结果");
        }
        else if (create_request_id_is_null || state_is_null || create_request_id_error || state_error || create_request_id_length > create_request_id.size())
        {
            std::cerr << "[错误] MySQL返回了无效的查询结果\n";
            result = 1;
        }
        else
        {
            const std::string create_request_id_value(create_request_id.data(), static_cast<std::size_t>(create_request_id_length));
            std::cout << "[找到] 创建请求ID=" << create_request_id_value << " 状态=" << static_cast<unsigned int>(state) << '\n';
        }
        if (!close_statement(connection, statement))
        {
            return 1;
        }
        return result;
    }
}

// 读取数据库配置并执行比赛 ID 查询。
int main(int argc, char *argv[])
{
    if (argc != 2)
    {
        std::cerr << "用法：" << argv[0] << " <比赛 ID>\n";
        return 1;
    }
    const char *database_password = std::getenv("DB_PASSWORD");
    if (database_password == nullptr || database_password[0] == '\0')
    {
        std::cerr << "[错误] 必须设置 DB_PASSWORD 环境变量\n";
        return 1;
    }
    const char *database_name = std::getenv("DB_NAME");
    if (database_name == nullptr || database_name[0] == '\0')
    {
        database_name = kDefaultDatabaseName;
    }
    if (mysql_library_init(0, nullptr, nullptr) != 0)
    {
        std::cerr << "[错误] 初始化MySQL客户端库失败\n";
        return 1;
    }
    MYSQL *connection = mysql_init(nullptr);
    if (connection == nullptr)
    {
        std::cerr << "[错误] 初始化MySQL连接失败\n";
        mysql_library_end();
        return 1;
    }
    unsigned int connect_timeout_seconds = 5U;
    if (mysql_options(connection, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout_seconds) != 0)
    {
        std::cerr << "[错误] 设置MySQL连接超时失败：" << mysql_error(connection) << '\n';
        mysql_close(connection);
        mysql_library_end();
        return 1;
    }
    if (mysql_real_connect(connection, kDatabaseHost, kDatabaseUser, database_password, database_name, kDatabasePort, nullptr, 0) == nullptr)
    {
        std::cerr << "[错误] 连接MySQL失败：" << mysql_error(connection) << '\n';
        mysql_close(connection);
        mysql_library_end();
        return 1;
    }
    const int result = lookup_match_by_id(connection, argv[1]);
    mysql_close(connection);
    mysql_library_end();
    return result;
}

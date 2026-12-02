cmake_minimum_required(VERSION 3.20)

project(OnlineGameBackend VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(online_game_backend_project_options INTERFACE)

target_compile_options(online_game_backend_project_options INTERFACE -Wall -Wextra -Wpedantic -Werror)

find_path(MYSQL_INCLUDE_DIR NAMES mysql.h PATH_SUFFIXES mysql REQUIRED)

find_library(MYSQLCLIENT_LIBRARY NAMES mysqlclient REQUIRED)

find_package(PkgConfig REQUIRED)

pkg_check_modules(HIREDIS REQUIRED IMPORTED_TARGET hiredis)

add_library(online_game_backend_mysql INTERFACE)

target_include_directories(online_game_backend_mysql SYSTEM INTERFACE "${MYSQL_INCLUDE_DIR}")

target_link_libraries(online_game_backend_mysql INTERFACE "${MYSQLCLIENT_LIBRARY}")

add_library(online_game_backend_storage STATIC
    storage/mysql/match_repository.cpp
    storage/mysql/mysql_RAII.cpp
    storage/mysql/player_repository.cpp
    storage/mysql/settlement_repository.cpp
    storage/redis/redis_client.cpp
    storage/redis/session_store.cpp
    storage/redis/summary_cache.cpp
)

target_include_directories(online_game_backend_storage
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(online_game_backend_storage
    PUBLIC
        online_game_backend_mysql
        PkgConfig::HIREDIS
    PRIVATE
        online_game_backend_project_options
)

add_library(online_game_backend_player_data STATIC
    player_data/session_service.cpp
    player_data/player_service.cpp
)
target_link_libraries(online_game_backend_player_data PUBLIC online_game_backend_storage PRIVATE online_game_backend_project_options)

add_library(online_game_backend_match_queue STATIC
    match_queue.cpp
)

target_include_directories(online_game_backend_match_queue
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(online_game_backend_match_queue
    PRIVATE
        online_game_backend_project_options
)

add_library(online_game_backend_lobby STATIC
    lobby/lobby_service.cpp
)

target_link_libraries(online_game_backend_lobby
    PUBLIC
        online_game_backend_match_queue
        online_game_backend_player_data
    PRIVATE
        online_game_backend_project_options
)

add_executable(online_game_backend_smoke apps/project_smoke_main.cpp)

target_link_libraries(online_game_backend_smoke PRIVATE online_game_backend_project_options)

add_executable(online_game_backend_match_lookup apps/match_lookup_main.cpp)

target_link_libraries(online_game_backend_match_lookup
    PRIVATE
        online_game_backend_project_options
        online_game_backend_storage
        online_game_backend_mysql
)

add_executable(online_game_backend_match_id_lookup apps/match_id_lookup_main.cpp)

target_link_libraries(online_game_backend_match_id_lookup PRIVATE online_game_backend_project_options online_game_backend_mysql)

include(CTest)

if(BUILD_TESTING)
    find_package(GTest REQUIRED)

    add_executable(online_game_backend_smoke_test tests/project_smoke_test.cpp)
    target_link_libraries(online_game_backend_smoke_test PRIVATE online_game_backend_project_options GTest::gtest_main)

    include(GoogleTest)
    gtest_discover_tests(online_game_backend_smoke_test)

    add_executable(online_game_backend_player_repository_test
        tests/player_repository_test.cpp
    )
    target_link_libraries(online_game_backend_player_repository_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_storage
            GTest::gtest
    )
    gtest_discover_tests(online_game_backend_player_repository_test)

    add_executable(online_game_backend_redis_client_test
        tests/redis_client_test.cpp
    )

    target_link_libraries(
        online_game_backend_redis_client_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_storage
            GTest::gtest_main
    )

    gtest_discover_tests(
        online_game_backend_redis_client_test
    )

    add_executable(online_game_backend_settlement_repository_test
        tests/settlement_repository_test.cpp
    )

    target_link_libraries(
        online_game_backend_settlement_repository_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_storage
            GTest::gtest
    )

    gtest_discover_tests(
        online_game_backend_settlement_repository_test
    )

    find_package(Threads REQUIRED)

    add_executable(online_game_backend_match_repository_test
        tests/match_repository_test.cpp
    )

    target_link_libraries(
        online_game_backend_match_repository_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_storage
            GTest::gtest
            Threads::Threads
    )

    gtest_discover_tests(
        online_game_backend_match_repository_test
        PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
    )

    add_executable(online_game_backend_match_queue_test
        tests/match_queue_test.cpp
    )

    target_link_libraries(online_game_backend_match_queue_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_match_queue
            GTest::gtest_main
            Threads::Threads
    )

    gtest_discover_tests(
        online_game_backend_match_queue_test
        PROPERTIES TIMEOUT 30
    )

    add_executable(online_game_backend_match_queue_day12_integration_test
        tests/day12_match_queue_integration_test.cpp
    )

    target_link_libraries(online_game_backend_match_queue_day12_integration_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_match_queue
            GTest::gtest_main
            Threads::Threads
    )

    gtest_discover_tests(
        online_game_backend_match_queue_day12_integration_test
        PROPERTIES TIMEOUT 30
    )

    add_executable(online_game_backend_session_store_test tests/session_store_test.cpp)
    target_link_libraries(online_game_backend_session_store_test PRIVATE online_game_backend_project_options online_game_backend_storage GTest::gtest Threads::Threads)
    gtest_discover_tests(online_game_backend_session_store_test PROPERTIES TIMEOUT 30)

    add_executable(online_game_backend_session_service_test tests/session_service_test.cpp)
    target_link_libraries(online_game_backend_session_service_test PRIVATE online_game_backend_project_options online_game_backend_player_data GTest::gtest)
    gtest_discover_tests(online_game_backend_session_service_test)

    add_executable(online_game_backend_player_service_test tests/player_service_test.cpp)
    target_link_libraries(online_game_backend_player_service_test
        PRIVATE online_game_backend_project_options online_game_backend_player_data online_game_backend_lobby GTest::gtest Threads::Threads
    )
    gtest_discover_tests(online_game_backend_player_service_test PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

include("${PROJECT_SOURCE_DIR}/cmake/SummaryCacheTests.cmake")

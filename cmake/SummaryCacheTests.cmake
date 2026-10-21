if(BUILD_TESTING)
    if(NOT TARGET online_game_backend_storage)
        message(FATAL_ERROR "找不到已有存储目标 online_game_backend_storage，请按当前工程目标名接入")
    endif()
    if(NOT TARGET GTest::gtest_main)
        find_package(GTest REQUIRED)
    endif()
    find_package(Threads REQUIRED)

    add_executable(online_game_backend_summary_cache_test "${PROJECT_SOURCE_DIR}/tests/summary_cache_test.cpp")
    target_include_directories(online_game_backend_summary_cache_test
        PRIVATE
            "${PROJECT_SOURCE_DIR}/storage/redis"
            "${PROJECT_SOURCE_DIR}/storage"
    )
    target_link_libraries(online_game_backend_summary_cache_test
        PRIVATE
            online_game_backend_project_options
            online_game_backend_storage
            GTest::gtest_main
            Threads::Threads
    )

    include(GoogleTest)
    gtest_discover_tests(online_game_backend_summary_cache_test PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
endif()

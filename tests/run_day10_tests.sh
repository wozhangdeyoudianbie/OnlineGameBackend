#!/usr/bin/env bash
set -euo pipefail

mode="${1:-normal}"
case "$mode" in
    normal) task_build_dir="build" ;;
    asan) task_build_dir="build/asan-day10" ;;
    *) printf '用法：bash run_day10_tests.sh normal 或 asan\n' >&2; exit 2 ;;
esac

if [[ ! -f CMakeLists.txt || ! -f player_data/player_service.h ]]; then
    printf '请在 ~/OnlineGameBackend 工程根目录执行此脚本。\n' >&2
    exit 2
fi

for task_case in ReadableCacheMissAndDeniedRefillStillReturnMysqlSummary WinnerDeletionDeniedStillDeletesLoserAndPreservesSettlement IsolatedRedisFlushRequiresNewSessionAndPreservesMysqlFacts LateOldRefillCanBeStaleUntilItsOwnTtlExpires; do
    if ! grep -q "$task_case" tests/player_service_test.cpp; then
        printf '尚未接入补充业务测试：缺少 %s\n' "$task_case" >&2
        exit 2
    fi
done

sudo docker compose up -d --wait mysql redis
if [[ -z "${DB_PASSWORD:-}" ]]; then
    read -r -s -p 'MySQL p2 测试账号密码：' DB_PASSWORD
    printf '\n'
fi
export DB_PASSWORD
export P2_REDIS_HOST=127.0.0.1
export P2_REDIS_PORT=16379
export P2_TEST_REDIS_DB="${P2_TEST_REDIS_DB:-15}"

if [[ "$mode" == "normal" ]]; then
    cmake -S . -B "$task_build_dir" -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
else
    export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
    export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
    cmake -S . -B "$task_build_dir" -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON \
        -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
fi

cmake --build "$task_build_dir" --parallel 2
ctest --test-dir "$task_build_dir" --output-on-failure --no-tests=error --timeout 60 -j 1
git diff --check

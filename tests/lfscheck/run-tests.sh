#!/bin/bash
#-------------------------------------------#
# A script to run the lfscheck fault tests
#-------------------------------------------#

TIME_MOUNT=3
ANY_TEST_FAILED=0

HELP_MSG="Run lfscheck fault tests with:
\t-m | --mount.dir   : FUSE mount dir.
\t-r | --root.dir    : FUSE root dir.
\t-f | --fifo        : LazyFS faults FIFO path.
\t-l | --lazyfs.dir  : LazyFS project root directory (default: ../..).
\t-c | --config      : LazyFS config file path (default: \$LAZYFS_DIR/lazyfs/config/default.toml)."

if [ $# -eq 0 ]; then
    echo -e "$HELP_MSG"
    exit 1
fi

POSITIONAL_ARGS=()
while [[ $# -gt 0 ]]; do
  case $1 in
    -m|--mount.dir)
      MOUNT_DIR="$2"
      shift
      shift
      ;;
    -r|--root.dir)
      ROOT_DIR="$2"
      shift
      shift
      ;;
    -f|--fifo)
      FIFO_PATH="$2"
      shift
      shift
      ;;
    -l|--lazyfs.dir)
      LAZYFS_DIR="$2"
      shift
      shift
      ;;
    -c|--config)
      CONFIG_PATH="$2"
      shift
      shift
      ;;
    -h|--help)
      echo -e "$HELP_MSG"
      exit 0
      ;;
    *)
      echo "Unknown option $1"
      exit 1
      ;;
  esac
done

set -- "${POSITIONAL_ARGS[@]}"

LAZYFS_DIR="${LAZYFS_DIR:-$(realpath "../..")}"
CONFIG_PATH="${CONFIG_PATH:-$LAZYFS_DIR/lazyfs/config/default.toml}"

MOUNT_SCRIPT="$LAZYFS_DIR/lazyfs/scripts/mount-lazyfs.sh"
UMOUNT_SCRIPT="$LAZYFS_DIR/lazyfs/scripts/umount-lazyfs.sh"
TEST_BIN_DIR="$(realpath "build")"

log_with_time() {
    now=$(date +"%T")
    echo -e "[$now] $1"
}

is_mounted() {
    findmnt -T "$MOUNT_DIR" | grep -q lazyfs
}

remount_lazyfs() {
    log_with_time "remounting LazyFS..."
    "$UMOUNT_SCRIPT" -m "$MOUNT_DIR" > /dev/null 2>&1 || true
    sleep 1
    cd "$LAZYFS_DIR/lazyfs"
    "$MOUNT_SCRIPT" -c "$CONFIG_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" > /dev/null 2>&1
    cd - > /dev/null
    sleep "$TIME_MOUNT"

    if is_mounted; then
        log_with_time "LazyFS remounted successfully"
        return 0
    else
        log_with_time "\e[31mFailed to remount LazyFS\e[0m"
        return 1
    fi
}

run_test() {
    local test_name="$1"
    shift
    local test_args="$@"

    log_with_time "running \e[33m'$test_name' ⏳\e[0m"
    log_with_time "args: $test_args"

    if "$TEST_BIN_DIR/$test_name" $test_args; then
        log_with_time "test \e[32m'$test_name' passed ✓\e[0m"
        return 0
    else
        ANY_TEST_FAILED=1
        log_with_time "test \e[31m'$test_name' failed ✗\e[0m"
        return 1
    fi
}

#-------------------------------------------#

log_with_time "starting lfscheck fault tests"
log_with_time "mount=$MOUNT_DIR root=$ROOT_DIR fifo=$FIFO_PATH lazyfs=$LAZYFS_DIR"

if ! is_mounted; then
    log_with_time "LazyFS not mounted, mounting now..."
    cd "$LAZYFS_DIR/lazyfs"
    "$MOUNT_SCRIPT" -c "$CONFIG_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" > /dev/null 2>&1
    cd - > /dev/null
    sleep "$TIME_MOUNT"

    if ! is_mounted; then
        log_with_time "\e[31mFailed to mount LazyFS\e[0m"
        exit 1
    fi
fi

# Sync-pages tests (do not crash LazyFS).
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_all -z 16384 -fi all
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_first_half -z 16384 -fi first-half
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_second_half -z 16384 -fi second-half
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_first -z 8192 -fi first
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_last -z 8192 -fi last
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_first_and_last -z 16384 -fi first-and-last
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_interleaved -z 16384 -fi interleaved
run_test test_sync_pages -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p sync_numbered -z 16384 -fi 1,3

# Torn-op tests (crashes LazyFS).
run_test test_torn_op -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p torn_op_parts -z 4096 \
    --parts=4 --persist=1,3 --return=true
remount_lazyfs

run_test test_torn_op -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p torn_op_bytes -z 4096 \
    --parts-bytes=1024,2048,1024 --persist=2 --return=true
remount_lazyfs

# Torn-seq test (crashes LazyFS).
run_test test_torn_seq -f "$FIFO_PATH" -m "$MOUNT_DIR" -r "$ROOT_DIR" -p torn_seq -n 2 -z 4096 \
    --persist=2 --return=true
remount_lazyfs

#-------------------------------------------#

if [ $ANY_TEST_FAILED -eq 1 ]; then
    log_with_time "\e[31mSome tests failed!\e[0m"
    exit 1
else
    log_with_time "\e[32mAll tests passed!\e[0m"
    exit 0
fi

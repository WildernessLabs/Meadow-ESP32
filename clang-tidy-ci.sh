#!/bin/bash
#
#   Run clang-tidy over the project and fail if it reports anything.
#
#   This is the entry point used by the GitHub Actions workflow, and is meant to run
#   inside the espressif/idf container.  It can also be run locally against the same
#   container to reproduce a CI failure:
#
#       docker run --rm -v $PWD:/project -w /project espressif/idf:release-v6.1 \
#           ./clang-tidy-ci.sh
#
#   It writes build/ and test/build/ as the container's user, so run it in a clone rather
#   than in a tree whose builds you want to keep.
#
#   clang-tidy only needs the compile commands, which CMake writes when it configures a
#   project, so neither project is built.  The main project is configured first: the test
#   project includes its build/config.
#
#   clang-tidy and run-clang-tidy come from esp-clang, which the image does not install, so
#   that is done here.  Using esp-clang rather than the distribution's clang-tidy keeps the
#   checks the same as a developer's ./clang-tidy.sh.
#

set -e
scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"
cd "$scriptdir"

#
#   Run a step, showing the tail of its log if it fails.
#
run_step()
{
    local name="$1"
    local log="$2"
    shift 2
    echo "$name"
    if ! "$@" > "$log" 2>&1; then
        echo "$name failed:"
        tail -40 "$log"
        exit 1
    fi
}

. "$IDF_PATH/export.sh" > /dev/null 2>&1

run_step "Installing esp-clang" /tmp/esp-clang-install.txt python "$IDF_PATH/tools/idf_tools.py" install esp-clang
. "$IDF_PATH/export.sh" > /dev/null 2>&1
echo "Using $(clang-tidy --version | grep -m1 -o 'LLVM version [0-9.]*')"

run_step "Configuring the application" /tmp/configure-main.txt ./build.sh --configure
run_step "Configuring the tests" /tmp/configure-test.txt bash -c "cd test && ./build.sh --configure"

./clang-tidy.sh --fail --summary --jobs=$(nproc)

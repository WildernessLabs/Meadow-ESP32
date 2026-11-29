#!/bin/bash

set -e
scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"

#
#   generate_build_info rewrites the tracked build_info.template file as scratch
#   space.  This trap restores it on every exit path - success, an error under
#   set -e, or a signal - so a failed build cannot leave the tree dirty or
#   poison the next build with stale version data.
#
restore_tracked_build_files() {
  git checkout HEAD "$scriptdir/main/build_info.template" 2>/dev/null || true
  rm -f "$scriptdir/main/build_info.template.bak"
}
trap restore_tracked_build_files EXIT

#
#   Work out the OS so that we can change actions per OS where necessary.
#
shopt -s nocasematch
case "$(uname -a)" in
  *darwin*)
    OS="mac"
    ;;
  *linux*)
    OS="linux"
    ;;
  cygwin*|mingw32*|msys*|mingw*)
    OS="windows"
    ;;
  *)
    OS="unknown"
    ;;
esac


# Check if the shell is interactive.
if [[ $- == *i* ]]; then
  red=`tput setaf 1`
  green=`tput setaf 2`
  reset=`tput sgr0`
fi

VERBOSE=true
CLEAN=false
FULLCLEAN=false
HELP=false
DRYRUN=false
IDF_FLAGS=""
IDF_DEFINES=""
DEBUG_SELECTIONS=""
TEST_SELECTIONS=""
FLASH=false
GENERATE_SBOM=false
BUILD=false
QEMU=false
EMULATOR=false

#
#   Work out which options are on the command line.
#
for i in "$@"
do
case $i in
    -v|--verbose)
    VERBOSE=true
    ;;
    -s|--silent)
    VERBOSE=false
    ;;
    -b|--build)
    BUILD=true
    IDF_FLAGS+=" build"
    ;;
    --configure)
    IDF_FLAGS+=" reconfigure"
    ;;
    -c|--clean)
    IDF_FLAGS+=" clean"
    ;;
    --fullclean)
    FULLCLEAN=true
    ;;
    --flash)
    FLASH=true
    ;;
    -q|--qemu)
    QEMU=true
    ;;
    --emulator)
    EMULATOR=true
    ;;
    -tm|--tracemessages)
    IDF_DEFINES+=" -DTRACE_MESSAGES=1"
    ;;
    --sysview)
    IDF_DEFINES+=" -DSYSVIEW=1"
    ;;
    --heaptrace)
    IDF_DEFINES+=" -DHEAPTRACE=1"
    ;;
    --develop)
    IDF_DEFINES+=" -DDEBUG=1"
    ;;
    --debug)
    DEBUG=true
    ;;
    --dryrun)
    DRYRUN=true
    ;;
    -f|--flash)
    # IDF_FLAGS+=" flash"
    FLASH=true
    ;;
    -m|--monitor)
    IDF_FLAGS+=" monitor"
    ;;
    -d=*|--debug=*)
    DEBUG_SELECTIONS="${i#*=}"
    ;;
    --sbom)
    GENERATE_SBOM=true
    ;;
    -h|--help)
    HELP=true
    ;;
    *)
    printf "Unknown command line option ($i)."
    printf "Run build.sh --help for information on valid options."
    exit 1
    ;;
esac
done

if [[ $# -eq 0 ]]; then
    # No arguments were passed
    echo "No arguments supplied, performing default build."
    BUILD=true
    IDF_FLAGS+=" build"
fi

if $HELP; then
    echo "$0: Build the ESP code for Meadow"
    echo ""
    echo "Default action: Build the ESP application in release mode."
    echo ""
    echo "Options:"
    echo "-h | --help             Display this message"
    echo "-c | --clean            Perform a clean build"
    echo "--configure             Configure the project without building it, which writes compile_commands.json"
    echo "-f | --flash            Flash the ESP32 with the bootloader, partition table and application code"
    echo "-m | --monitor          Connect to the serial port for application monitoring"
    echo "-q | --qemu             Generate a QEMU flash image from the build output"
    echo "--fullclean             Perform a full clean followed by a build"
    echo "--emulator              Build for esp-emu: ESP32-S3 target in build-esp32s3/, plus build-esp32s3/merged_flash.bin."
    echo "                        The ESP32 build in build/ is left as it is.  Cannot be used with --flash."
    echo "-v | --verbose          Display commands as they are executed (default)"
    echo "-s | --silent           Execute commands silently"
    echo "-tm | --tracemessages   Enable trace and debug message output."
    echo "--dryrun                Perform a dry run (do not execute commands)"
    echo "--sbom                  Generate a Software Bill of Materials (SBOM) in SPDX format."
    echo "-d=* | --debug=*        Turn on debug for selected system(s). Valid values (comma separated): WIFI, SPI, BT, SYSTEM."
    echo "--develop               Enable development mode (adds -DDEVELOP=1 to the build)"
    echo "--sysview               Build with SEGGER SystemView tracing over JTAG (merges sdkconfig.sysview)."
    echo "                        Use with --fullclean when changing to or from a SystemView build."
    echo "--heaptrace             With --sysview, send every allocation and free to the host (merges sdkconfig.heaptrace)."
    echo ""
    exit 0
fi

#
#   The emulator build targets the ESP32-S3 (esp-emu has no ESP32) through its own CMake
#   preset, so it has its own build directory, sdkconfig and component lock file.  idf.py
#   takes the preset from IDF_PRESET; the name has spaces, so it cannot go in IDF_FLAGS.
#
BUILD_DIR="$scriptdir/build"
if $EMULATOR; then
    if $FLASH; then
        echo "--emulator builds for the ESP32-S3 in esp-emu and cannot be flashed to a Meadow board."
        exit 1
    fi
    export IDF_PRESET="Emulator-ESP-IDF 6.1"
    BUILD_DIR="$scriptdir/build-esp32s3"
fi

run_command() {
  if $VERBOSE || $DRYRUN; then
    echo "Executing command: $1"
    if ! $DRYRUN; then
        $1
    fi
  else
    if ! $DRYRUN; then
        $1 &>/dev/null
    fi
  fi
}

check_command_status() {
  exit_status=$?
  if [ $exit_status -ne 0 ]; then
    printf " ${red}error${reset}\n"
    if ! $VERBOSE; then
        printf "Re-run the script with --verbose flag to see the output.\n"
    fi
    exit 1
  else
    printf " ${green}success${reset}\n"
  fi
}

get_git_commit_hash() {
  REPO_PATH=$1
  echo `git -C $REPO_PATH rev-parse HEAD`
}

get_git_branch_or_tag() {
  REPO_PATH=$1
  REF=$(git -C $REPO_PATH describe --tags --exact-match 2> /dev/null || git -C $REPO_PATH symbolic-ref -q --short HEAD)
  echo "${REF//\//-}"
}

get_version_change_distance() {
  REPO_PATH=$1
  origin=$(git log -n 1 --oneline $scriptdir/version.txt  | cut -f 1 -d " ")
  distance=$(git log --oneline ${origin}..HEAD | wc -l)
  echo $distance
}

sedFriendly() {
  result=$(echo $1 | sed -r 's/([\$\.\*\/\[\\^])/\\\1/g'|sed 's/[]]/\[]]/g')
  echo $result
}

inject_value() {
  KEY=$1
  VALUE=$(eval echo '${'$KEY'}')
  REPLACEMENT=$(sedFriendly $VALUE)
  FILE=$2
  echo "Replacing ###${KEY}### with ${VALUE} in $FILE"
  sed -i.bak 's/###'${KEY}'###/'${REPLACEMENT}'/g' $FILE
}

generate_build_info() {
  printf "Generating build info..."

  if [ "$scriptdir" == "/project" ]; then
    git config --global --add safe.directory /project
  fi

  BUILD_GIT_HASH=$(get_git_commit_hash .)
  BUILD_GIT_REF=$(get_git_branch_or_tag .)

  read -r BUILD_VERSION_STRING<$scriptdir/version.txt || true
  IFS='.' read -ra BUILD_VERSION <<< "$BUILD_VERSION_STRING"
  VERSION_MAJOR=${BUILD_VERSION[0]}
  VERSION_MINOR=${BUILD_VERSION[1]}
  VERSION_REVISION=${BUILD_VERSION[2]}

  VERSION_BUILD=$(get_version_change_distance $1)

  #
  #   The full version goes to CMake as PROJECT_VER (the application descriptor's
  #   version) rather than into version.txt.  ESP-IDF makes version.txt a configure
  #   dependency, so rewriting it, and restoring it afterwards, made every build
  #   rerun CMake and made CLion, which shares build/, reload the project.  As a
  #   cache entry, PROJECT_VER only reruns CMake when the version changes.
  #
  IDF_DEFINES+=" -DPROJECT_VER=$VERSION_MAJOR.$VERSION_MINOR.$VERSION_REVISION.$VERSION_BUILD"

  echo Calculated version: ${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_REVISION}.${VERSION_BUILD} '('${BUILD_GIT_HASH:0-8}:${BUILD_GIT_REF}')'

  git checkout HEAD $scriptdir/main/version.h

  #
  # Get the date / time components in UTC format.
  #
  # These macros may look odd but the date formatting can return date components in the form
  # 00, 01, 02 etc and these when compiled are taken as octal numbers.  This means 09 is an
  # invalid number for the compiler so it it is necessary to remove the leading 0 and put it
  # back when formatting the date/time output for the user.
  #
  BUILD_DAY=$((10#`date -u +"%d"`))
  BUILD_TWO_DIGIT_DAY=`date -u +"%d"`
  BUILD_MONTH=$((10#`date -u +"%m"`))
  BUILD_TWO_DIGIT_MONTH=`date -u +"%m"`
  BUILD_MONTH_NAME=`date -u +"%b"`
  BUILD_YEAR=$((10#`date -u +"%y"`))
  BUILD_HOUR=$((10#`date -u +"%H"`))
  BUILD_TWO_DIGIT_HOUR=`date -u +"%H"`
  BUILD_MINUTE=$((10#`date -u +"%M"`))
  BUILD_TWO_DIGIT_MINUTE=`date -u +"%M"`
  BUILD_SECOND=$((10#`date -u +"%S"`))
  BUILD_TWO_DIGIT_SECOND=`date -u +"%S"`
  BUILD_HASH="0x${BUILD_GIT_HASH:0-8}"

  for s in $(echo VERSION_MAJOR VERSION_MINOR VERSION_REVISION VERSION_BUILD BUILD_DAY BUILD_TWO_DIGIT_DAY BUILD_MONTH BUILD_TWO_DIGIT_MONTH BUILD_MONTH_NAME BUILD_YEAR BUILD_HOUR BUILD_TWO_DIGIT_HOUR HOUR BUILD_MINUTE BUILD_TWO_DIGIT_MINUTE BUILD_SECOND BUILD_TWO_DIGIT_SECOND BUILD_HASH BUILD_GIT_REF)
  do
    inject_value $s $scriptdir/main/build_info.template
  done
   cp $scriptdir/main/build_info.template $scriptdir/main/build_info.h

  printf " ${green}success${reset}\n"
}

generate_build_info

#
#   Work out if we need to add any defintions to enable logging.
#
if [ ! -z "$DEBUG_SELECTIONS" ]; then
    subsystems=$(echo $DEBUG_SELECTIONS | tr "," "\n")
    for subsystem in $subsystems
    do
        case $subsystem in
            wifi)
            IDF_DEFINES+=" -DWIFI_DEBUG=1"
            ;;
            spi)
            IDF_DEFINES+=" -DSPI_DEBUG=1"
            ;;
            system)
            IDF_DEFINES+=" -DSYSTEM_DEBUG=1 -DFILE_SYSTEM_DEBUG=1 -DCORE_DUMP_DEBUG=1"
            ;;
            coredump)
            IDF_DEFINES+=" -DCORE_DUMP_DEBUG=1"
            ;;
            messages)
            IDF_DEFINES+=" -DMESSAGES_DEBUG=1"
            ;;
            bt)
            IDF_DEFINES+=" -DBLUETOOTH_DEBUG=1"
            ;;
            thread)
            IDF_DEFINES+=" -DTHREAD_DEBUG=1"
            ;;
            *)
            printf "Unknown debug subsystem $subsystem.\n"
            printf "Run build.sh --help for information on valid options.\n"
            exit 1
            ;;
        esac
    done
fi

#
# Set the IDF variable in case we are running in a shell where eim has been used to install ESP-IDF.
#
IDF="$IDF_PATH/tools/idf.py"
#
#   idf.py takes the project from the current directory, so make sure that is the
#   directory holding this script.  Without this the script builds whichever project
#   the caller happened to be standing in.
#
cd "$scriptdir"


#
#   There are sometimes problems with old configuration in the build directory
#   so this removes the build directory before executing the full clean.
#
#   The managed components are removed too.  idf.py fullclean tries to remove
#   them but refuses when any of their files differ from the installed copy,
#   which is the state an interrupted install (CLion reconfiguring the shared
#   build directory at the same time, for example) leaves behind.  Nothing in
#   managed_components is edited by hand, and the component manager restores it
#   from its cache on the next build.
#
if $FULLCLEAN; then
    run_command "rm -Rf $BUILD_DIR"
    run_command "rm -Rf $scriptdir/managed_components"
    run_command " $IDF fullclean"
    if ! $EMULATOR; then
        run_command "rm -f $scriptdir/sdkconfig"
    fi
fi

#
#   If we get here then we have stuff to do so fire up the build system.
#
#   First thing, delete the object file containing the version information so
#   we always get an updated version number and build time.
#
find . -name "AppMain.*.obj" -exec rm {} \;

if [[ ! -z $IDF_FLAGS ]]; then
    $IDF $IDF_DEFINES $IDF_FLAGS
fi

if [ $? -eq 0 ]; then
  if $FLASH; then
    $scriptdir/flash.sh
  fi
fi

#
# Generate the SBOM (Software Bill of Materials) in SPDX format and them check the SBOM and generate a report file.
#
if $GENERATE_SBOM; then
  echo "Generating SBOM..."
  esp-idf-sbom create --rem-unused --rem-config -o $scriptdir/sbom/MeadowComms.spdx $BUILD_DIR/project_description.json
  esp-idf-sbom check $scriptdir/sbom/MeadowComms.spdx -o $scriptdir/sbom/MeadowComms.txt
fi

#
# Generate checksums for binaries
#
if $BUILD; then
  md5sum  $BUILD_DIR/MeadowComms.bin | cut -d ' ' -f 1 > $BUILD_DIR/MeadowComms.bin.md5
  md5sum  $BUILD_DIR/bootloader/bootloader.bin | cut -d ' ' -f 1 > $BUILD_DIR/bootloader/bootloader.bin.md5
  md5sum  $BUILD_DIR/partition_table/partition-table.bin | cut -d ' ' -f 1 > $BUILD_DIR/partition_table/partition-table.bin.md5
fi

#
#   esp-emu takes the whole flash as one image: bootloader, partition table and application.
#
if $EMULATOR && $BUILD; then
  $IDF merge-bin -o $BUILD_DIR/merged_flash.bin
fi

#
#   Generate the QEMU flash image.  This uses the shared script so that the
#   application and test builds produce images the same way.
#
if $QEMU; then
  $scriptdir/qemu-image.sh $BUILD_DIR
fi

now=$(date +"%T")
printf "Build of version $VERSION_MAJOR.$VERSION_MINOR.$VERSION_REVISION.$VERSION_BUILD (${BUILD_GIT_HASH:0-8}:$BUILD_GIT_REF) finished at $now\n"

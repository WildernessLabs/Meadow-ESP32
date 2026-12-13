#!/bin/bash
#
#   Flash the test application to the ESP32 over JTAG using OpenOCD.
#
#   -a, --all       Flash the bootloader and partition table as well as the application.
#   -q, --quiet     Hide the OpenOCD output.
#
#   ESP-IDF must be activated: the configurations use the Espressif OpenOCD
#   (program_esp) and its scripts, found through OPENOCD_SCRIPTS.
#

scriptdir="$( cd "$(dirname "$0")" ; pwd -P )"

# Check if the shell is interactive.
if [[ $- == *i* ]]; then
  red=`tput setaf 1`
  green=`tput setaf 2`
  reset=`tput sgr0`
fi

VERBOSE=true
script="$scriptdir/../flash-app.cfg"

for i in "$@"
do
case $i in
    -a|--all)
    script="$scriptdir/../flash-all.cfg"
    ;;
    -v|--verbose)
    VERBOSE=true
    ;;
    -q|--quiet)
    VERBOSE=false
    ;;
    *)
    echo "Unknown option: $i"
    exit 1
    ;;
esac
done

if [ -z "$OPENOCD_SCRIPTS" ] || [ ! -d "$OPENOCD_SCRIPTS" ]; then
  printf "${red}error${reset}: OPENOCD_SCRIPTS is not set; activate ESP-IDF first.\n"
  exit 1
fi

#
#   The configurations name the binaries relative to the current directory: test/build here.
#
cd "$scriptdir" || exit 1

#
#   Flash the board with openocd
#
printf "Flashing ESP32 binaries using OpenOCD...\n"

command=(openocd -s "$OPENOCD_SCRIPTS" -f "$script")
if $VERBOSE; then
  echo "${command[@]}"
  "${command[@]}"
else
  "${command[@]}" &>/dev/null
fi

if [ $? -ne 0 ]; then
  printf "${red}error${reset}\n"
  if ! $VERBOSE; then
    printf "Run without --quiet to see the OpenOCD output.\n"
  fi
  exit 1
fi
printf "${green}success${reset}\n"

# MeadowComms Build and Deployment

The MeadowComms application runs on the ESP32 as a native application built using the ESP-IDF.

## Docker Image

The application can be built using the Docker image supplied by Espressif.  Documentation on the Docker image can be found [on the Espressif web site](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/tools/idf-docker-image.html).

The system can be built by executing the following command:

`docker run --rm -v $PWD:/project -w /project espressif/idf:release-5.3 idf.py build`

> Note: The build process can sometimes fail as the clean process (`idf.py clean`) does not always fully clean the previous build.  Execute the command `rm -R build` if the build fails.

It is currently not possible to deploy the system using the Docker image on Windows or Mac as the serial ports are not passed through to the Docker image.  It is necessary to use the native tools to deploy the application.

## Native Tools

### Installation Using VS Code

The native tools are probably best installed using the [VSCode extension](https://marketplace.visualstudio.com/items?itemName=espressif.esp-idf-extension).  This extension can be used to check the installation prerequisites and to install the correct tools and SDK.  Ensure that `Release 5.3` or later is selected when deploying the tools.

### Manual Installation

The installation guide for a manual installation can be found in the Espressif [installation documentation](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/get-started/index.html).

### Build

Comprehensive build instructions are available in the [Building the System](Building.md) documentation. This includes details about all available build options, debug configurations, and troubleshooting.

For quick reference, it is recommended that the system should be built using the `bash` script `build.sh`:

```bash
./build.sh --build          # Release build
./build.sh --develop        # Development build with debug symbols
./build.sh --help           # Display all available options
```

See [Building the System](Building.md) for complete details.

### Static Analysis with clang-tidy

`clang-tidy.sh` runs clang-tidy over the C++ sources and lists what it finds, one issue per line, ordered by file and line.  It uses the clang-tidy from the ESP-IDF `esp-clang` package, so activate ESP-IDF first (`source ~/.espressif/tools/activate_idf_v6.1.sh`).

clang-tidy needs the compile commands of a build.  The test build covers `components/F7Services` and the tests, and the main build adds `main/`, so build first:

```bash
(cd test && ./build.sh --build)
./build.sh --build
```

The compile commands are only rewritten by a build, so `clang-tidy.sh` warns when they look out of date: a `.cpp` file under `components/F7Services`, `main` or `test/main` that no build lists (`F7Services` finds its sources with `GLOB_RECURSE`, so a new file needs CMake to run again), or a tracked `CMakeLists.txt`, `sdkconfig` file or `idf_component.yml` changed since the build that uses it.  The warning does not stop the run; switching branches also triggers it.  Build again to clear it.

CMake writes the compile commands when it configures a project, so `--configure` is enough if you have not built: it configures without compiling anything.  Configure the application first, as the test project includes its `build/config`:

```bash
./build.sh --configure
(cd test && ./build.sh --configure)
```

Then:

```bash
./clang-tidy.sh --summary                                             # Everything, with counts by check and by file
./clang-tidy.sh --output=bluetooth.txt 'Bluetooth/'                   # One area, issue list to a file
./clang-tidy.sh --checks='-*,readability-make-member-function-const' '(WiFi|System)/'
./clang-tidy.sh --checks='-*,modernize-use-auto' --fix 'Messaging/Encoders\.cpp'
./clang-tidy.sh --help                                                # All options
```

- The file argument is a regular expression matched against each source file's full path.  Quote it.  Headers are checked through the sources that include them.
- `--checks` takes clang-tidy's form: `-*` turns everything off, then each name or wildcard turns checks on, and a leading `-` turns one off again.  `clang-tidy --list-checks -checks='*'` lists them all.  Without `--checks`, the checks in `.clang-tidy` at the root are run; that file also says why each check it leaves out is off.  `--checks` is added to that list, so start it with `-*` to run only the checks you name.
- CLion reads the same `.clang-tidy` file, through Settings › Editor › Inspections › C/C++ › Static Analysis Tools › Clang-Tidy, "Prefer .clang-tidy files over IDE settings", which is on by default.  CLion runs its own, newer, clang-tidy, so it may show a few issues from checks that the ESP-IDF one does not have.
- `--fix` applies the fixes clang-tidy offers.  Read them before keeping them: they do not know the project conventions (for example, `modernize-use-nullptr` replaces the `NULL` that `memchr` and the other standard C functions are compared against), loop conversion picks poor variable names, and making one method `static` or `const` often lets another follow, so run the check again until it reports nothing.

#### clang-tidy in CI

The `clang-tidy` workflow (`.github/workflows/clang-tidy.yml`) runs on every push to `develop` and every pull request into it, and fails if clang-tidy reports anything.  It runs `clang-tidy-ci.sh` in the `espressif/idf:release-v6.1` container, which:

1. installs `esp-clang`, which the image does not include, so the checks are those of a developer's `./clang-tidy.sh` rather than of the distribution's clang-tidy;
2. configures the application and then the tests with `--configure`, without building them;
3. runs `./clang-tidy.sh --fail --summary`.

`--fail` makes `clang-tidy.sh` exit with status 1 if there is any issue, if clang could not parse a file (its issues would be missing), or if no file was checked.  To reproduce a failure locally, run the script in the same container, in a clone, as it writes `build/` and `test/build/` as root:

```bash
docker run --rm -v $PWD:/project -w /project espressif/idf:release-v6.1 ./clang-tidy-ci.sh
```

The image tag `release-v6.1` moves, and a later image can recommend a newer `esp-clang` with checks of its own; a new failure on unchanged code is likely to be that.  Fix the issues, or turn the check off in `.clang-tidy` with the reason, or suppress a single line with `// NOLINTNEXTLINE(check-name)` and a comment saying why.

The compile commands ESP-IDF writes are for the xtensa GCC compiler, which clang cannot use as they stand.  `tools/clang-tidy/make_database.py` rewrites them into `build/clang-tidy-database`: it drops the GCC-only options and names the picolibc headers that the toolchain's `-specs` file would otherwise select.  `clang-tidy.sh` remakes it whenever a build has changed the commands; `--database` forces it.  `tools/clang-tidy/apply_fixes.py` applies the fixes, as `clang-apply-replacements` is not part of `esp-clang`.

## Unit Testing

The project includes comprehensive unit tests for all subsystems. For complete testing instructions, including test setup, execution, and advanced features like heap tracing, see the [Testing Guide](Testing.md).

Quick test build:

```bash
cd test
./build.sh --build --flash --monitor
# Follow the interactive test menu
```

The application can be deployed using either:

* JTAG
* Serial port

Both of these ports can be accessed through the [ESP-Prog board](https://github.com/espressif/esp-iot-solution/blob/master/documents/evaluation_boards/ESP-Prog_guide_en.md).

#### JTAG

JTAG communication takes place over the 10 pin headers on the ESP-Prog and the Meadow development board.  The ESP-Prog and the Meadow development boards are connected using a standard 10 pin (2 x 5) 0.1" pitch IDC cable

Deployment using the JTAG interface is available through the `flash.sh` script.

Note that this method of deployment is faster than using the serial interface.

#### Serial

Serial deployment is possible using the 6-pin headers on the ESP-Prog board.  The connection between the ESP-Prog and the pogo board varies between the two revisions of the board.

Serial deployment on MacOS, Big Sur, requires version 3.5 of `pyserial` in order to function correctly.

Most of the Meadow development boards can accept a standard 6-pin IDC cable direct to the ESP-Prog serial interface.

Some of the development boards have the serial R<sub>x</sub> and T<sub>x</sub> pins crossed.  In this case it is necessary to use a modified 6-pin serial cable in order to establish communication with the host computer.  If a manual connection is made then use the diagram on the [Communication Interface](https://github.com/espressif/esp-iot-solution/blob/master/documents/evaluation_boards/ESP-Prog_guide_en.md#322-communication-interface) page as a guide.  Make a 1-1 connection between the pins on the ESP-Prog and the pogo board **except** pins 3 and 5.  These should be crossed, pin 3 on the ESP-Prog to pin 5 on the pogo board.

The ESP-Prog presents two serial ports to the host computer.  On a Mac these look something like `/dev/tty.serial14400` and `/dev/tty.serial14401`.  Experience has shown that the higher port number is connected to the serial interface through to the pogo board.

The serial connection can be checked by connecting a serial application the the serial port.  An unprogrammed ESP32 microcontroller will start and 900 milliseconds later the watchdog timer will expire and the chip will reset.  This repeats continuously. If a good connection has been made between the two boards then a repeating series of messages will appear on the connected serial application.

Once the correct port has been identified the `idf.py flash` command can be used to program the chip.  The full command required to flash the bootloader, partition table and the application is displayed at the end of the build process (`idf.py build`).

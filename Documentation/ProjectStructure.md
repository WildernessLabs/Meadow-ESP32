# Project Structure and Architecture

This document describes the organization of the MeadowComms project and the role of each major component.

## Directory Layout

```
Meadow-ESP32/
├── main/                        # Main application entry point
│   ├── AppMain.cpp             # Application startup code
│   ├── AppMain.hpp             # Application declarations
│   ├── version.h               # Version numbers, from build_info.h
│   ├── build_info.template     # Template build.sh fills in to make build_info.h
│   ├── EspEmuBtControllerStatus.c # Bluetooth controller status for the esp-emu build
│   ├── CMakeLists.txt          # Build configuration for main component
│   └── idf_component.yml       # Component metadata
│
├── components/F7Services/      # Core services and messaging system
│   ├── Messaging/              # Message dispatch and SPI communication
│   │   ├── IMessageDispatcher.hpp          # Dispatcher interface (mocked by the tests)
│   │   ├── MessageDispatcher.cpp/.hpp      # Routes messages to subsystems
│   │   ├── SpiTransportProvider.cpp/.hpp   # Handles SPI hardware interface
│   │   ├── Esp32Messaging.cpp/.hpp         # ESP32-specific messaging
│   │   ├── TransportProviderBase.cpp/.hpp  # Abstract transport layer
│   │   ├── RequestHandlerBase.cpp/.hpp     # Base class for request handlers
│   │   ├── Encoders.cpp/.hpp               # Message encoding/decoding
│   │   ├── PayloadReader.cpp/.hpp          # Bounds-checked reads from a request payload
│   │   └── SharedEnums.hpp                 # Shared constants and enums
│   │
│   ├── WiFi/                   # WiFi connectivity services
│   │   ├── WiFiRequestHandler.cpp/.hpp     # Handles WiFi requests
│   │   ├── AccessPoint.cpp                 # Soft access point (experimental)
│   │   ├── EmulatedEthernet.cpp            # QEMU Ethernet in place of WiFi (--qemuethernet test build)
│   │   └── PosixAPIHandlers.cpp            # POSIX socket API handlers
│   │
│   ├── Bluetooth/              # Bluetooth LE services
│   │   ├── BluetoothManager.cpp/.hpp       # Manages BLE device
│   │   ├── BluetoothRequestHandler.cpp/.hpp # Handles BT requests
│   │   ├── BluetoothService.cpp/.hpp       # BLE service definition
│   │   ├── BluetoothCharacteristic.cpp/.hpp # BLE characteristic
│   │   ├── BluetoothAttribute.cpp/.hpp     # BLE attribute base
│   │   ├── BluetoothDescriptor.cpp/.hpp    # BLE descriptor
│   │   ├── BluetoothHandleManager.cpp/.hpp # Manages BLE handles
│   │   ├── BluetoothPairing.cpp/.hpp       # Pairing and bonding (see BluetoothSecurity.md)
│   │   ├── BluetoothSecurityConfiguration.cpp/.hpp # The security settings from the configuration
│   │   ├── BluetoothServiceCollection.cpp/.hpp
│   │   ├── BluetoothCharacteristicDeclaration.cpp/.hpp
│   │   ├── BluetoothCharacteristicValue.cpp/.hpp
│   │   ├── BluetoothComponentName.hpp      # Component naming
│   │   └── Uuid.cpp/.hpp                   # UUID handling
│   │
│   ├── System/                 # System-level services
│   │   ├── SystemRequestHandler.cpp/.hpp   # Handles system requests
│   │   ├── FileSystem.cpp/.hpp             # LittleFS file operations
│   │   ├── NvsManager.cpp/.hpp             # Non-volatile storage (NVS)
│   │   ├── CoreDump.cpp/.hpp               # Core dump capture
│   │   ├── Thread.cpp/.hpp                 # Thread management
│   │   └── ThreadPool.cpp/.hpp             # Thread pool implementation
│   │
│   ├── Diagnostics/            # Diagnostic and debugging support (see Diagnostics.md)
│   │   ├── Diagnostics.cpp/.hpp            # Diagnostic snapshots
│   │   ├── Heap.cpp/.hpp                   # Heap checks and heap tracing
│   │   ├── Metrics.cpp/.hpp                # Counters, gauges and histograms
│   │   └── Profile.cpp/.hpp                # SystemView events
│   │
│   ├── Exceptions/             # Exception definitions
│   │   └── (Exception classes)
│   │
│   ├── test/                   # Unit tests
│   │   ├── CMakeLists.txt
│   │   ├── Readme.md
│   │   ├── Test*.cpp           # Individual test files
│   │   ├── TestHarness.cpp/.hpp
│   │   ├── TestAssertions.hpp
│   │   ├── TestEncoders.cpp/.hpp
│   │   ├── Test*Helpers.cpp/.hpp
│   │   ├── UnitTestConfiguration.cpp/.hpp  # Reads unittest.config.json
│   │   ├── MockMessageDispatcher.cpp/.hpp
│   │   └── MockTransportProvider.cpp/.hpp
│   │
│   ├── CMakeLists.txt          # Build configuration for F7Services
│   ├── idf_component.yml       # Component metadata
│   ├── Kconfig.projbuild       # Meadow menuconfig options
│   ├── Logging.cpp/.hpp        # Logging utilities
│   ├── Mapping.cpp/.hpp        # Enum mapping between systems
│   ├── Globals.hpp             # Global state and constants
│   ├── MutexLock.hpp           # Scoped FreeRTOS mutex lock
│   ├── Debug.hpp               # Debug macros and utilities
│   ├── Utils.cpp/.hpp          # General utility functions
│   ├── ProgressiveDelay.cpp/.hpp # Retry backoff implementation
│   └── Gpio.hpp                # GPIO definitions
│
├── test/                        # Standalone test build system
│   ├── build.sh                # Test build script
│   ├── flash.sh                # Test flash script
│   ├── run-tests.sh            # Drives the test menu on QEMU or a board
│   ├── gdbinit                 # GDB initialization
│   ├── readme.md               # Test documentation
│   ├── main/                   # Test application
│   ├── fsimage/                # Files mkfsimage.sh writes to the board (unittest.config.json)
│   ├── SupportScripts/         # TestRunner.py and the Bluetooth clients
│   └── CMakeLists.txt
│
├── Documentation/              # Project documentation
│   ├── Building.md             # Building instructions
│   ├── Testing.md              # Testing guide
│   ├── TestAutomationPlan.md   # How the test automation was planned and verified
│   ├── ProjectStructure.md     # This document
│   ├── BluetoothSecurity.md    # BLE pairing and bonding
│   ├── FirmwareUpdate.md       # Field updates (no OTA)
│   ├── CommunicationsOverview.md    # Communication protocol
│   ├── SPIProtocolOverview.md       # SPI protocol details
│   ├── MessageFormat.md        # Message structure
│   ├── Tools.md                # Development tools
│   ├── Diagnostics.md          # Debugging and diagnostics
│   ├── HintsAndTips.md         # Development tips
│   ├── EventProcessing.md      # Event system
│   ├── StoringConfiguration.md # NVS storage
│   ├── MappingValues.md        # Enum mapping
│   ├── SupportFiles/           # Documentation images
│   └── WaveDromFiles/          # Timing diagrams
│
├── CMakeLists.txt              # Top-level CMake configuration
├── build.sh                    # Main build script
├── clang-tidy.sh               # Static analysis (see Tools.md)
├── mkfsimage.sh                # Builds and flashes the LittleFS image
├── qemu.sh, qemu-image.sh      # Run the firmware under QEMU
├── sysview.sh                  # SystemView capture over JTAG
├── run-tests-ci.sh             # The CI test run
├── cmake/                      # WarningsAsErrors.cmake
├── tools/                      # clang-tidy, diagnostics and CLion support
├── sdkconfig                   # Current SDK configuration
├── sdkconfig.defaults          # Default SDK configuration
├── sdkconfig.develop           # Development configuration
├── sdkconfig.sysview           # SystemView tracing (--sysview)
├── sdkconfig.heaptrace         # Heap tracing to the host (--heaptrace)
├── partitions.csv              # Flash partition table (release)
├── partitions-develop.csv      # Flash partition table (--develop and the tests)
├── version.txt                 # Version information
└── README.md                   # Project overview
```

## Component Overview

### Core Components

#### main/
The main application component that serves as the entry point. Contains minimal code - primarily instantiates the `MessageDispatcher` and `SpiTransportProvider`, then exits. The actual work is done in the messaging and subsystem components.

**Key Files**:
- `AppMain.cpp`: Sets up the system and starts core services
- `build_info.h`: Generated by `build.sh` from `build_info.template` with the commit, branch and build time; not in source control

#### components/F7Services/

The main services component containing all business logic and subsystems.

### Subsystem Components

#### Messaging/
Handles inter-component communication and SPI protocol.

**Responsibilities**:
- Decoding incoming SPI messages from the STM32
- Routing messages to the appropriate subsystem handler
- Encoding and sending responses back to the STM32
- Managing message acknowledgements and error handling

**Key Classes**:
- `MessageDispatcher`: Routes messages to handlers
- `SpiTransportProvider`: Low-level SPI communication
- `RequestHandlerBase`: Base class for all request handlers
- `Encoders`: Encode/decode message headers and payloads

#### WiFi/
Manages WiFi connectivity and POSIX socket API.

**Responsibilities**:
- WiFi network scanning
- WiFi connection management
- WiFi event handling
- POSIX socket API implementation (socket, connect, send, recv, etc.)

**Key Classes**:
- `WiFiRequestHandler`: Processes WiFi requests
- `AccessPoint`: Manages AP scanning and connection

#### Bluetooth/
Manages Bluetooth LE services and characteristics.

**Responsibilities**:
- BLE service creation and management
- BLE characteristic handling
- BLE descriptor management
- BLE event handling

**Key Classes**:
- `BluetoothManager`: Manages overall BLE device state
- `BluetoothRequestHandler`: Processes BLE requests
- `BluetoothService`: Represents a BLE service
- `BluetoothCharacteristic`: Represents a BLE characteristic
- `BluetoothAttribute`: Base class for BLE attributes

#### System/
Manages system-level services and resources.

**Responsibilities**:
- File system (LittleFS) operations
- Non-volatile storage (NVS) management
- System configuration storage and retrieval
- Thread management and thread pool
- Core dump capture and analysis

**Key Classes**:
- `SystemRequestHandler`: Processes system requests
- `FileSystem`: LittleFS file operations
- `NvsManager`: Non-volatile storage access
- `ThreadPool`: Manages worker threads
- `CoreDump`: Captures and manages core dumps

### Support Components

#### Logging/
Provides logging infrastructure on top of ESP-IDF's logging library, to the UART, UDP or SystemView (`Logging::Configure`).  Log through it rather than the `ESP_LOGx` macros.

#### Mapping/
Maps enums and constants between NuttX and ESP-IDF representations (e.g., socket options, error codes).

#### Globals/
Shared global state and constants.

#### Utils/
General utility functions used across subsystems.

## Message Flow Architecture

The system uses a message-based architecture for communication between STM32 and ESP32.  The classes that carry a message are:

```mermaid
classDiagram
    direction LR

    class IMessageDispatcher {
        <<interface>>
    }
    class TransportProviderBase {
        <<abstract>>
    }
    class RequestHandlerBase {
        <<abstract>>
    }

    IMessageDispatcher <|.. MessageDispatcher
    IMessageDispatcher <|.. MockMessageDispatcher
    TransportProviderBase <|-- SpiTransportProvider
    TransportProviderBase <|-- MockTransportProvider
    RequestHandlerBase <|-- WiFiRequestHandler
    RequestHandlerBase <|-- BluetoothRequestHandler
    RequestHandlerBase <|-- SystemRequestHandler

    MessageDispatcher o-- TransportProviderBase : sets up
    MessageDispatcher *-- WiFiRequestHandler : creates
    MessageDispatcher *-- BluetoothRequestHandler : creates
    MessageDispatcher *-- SystemRequestHandler : creates
    TransportProviderBase --> MessageDispatcher : whole requests
    RequestHandlerBase --> IMessageDispatcher : responses and events
    SystemRequestHandler *-- ThreadPool : shared pool
    WiFiRequestHandler ..> ThreadPool : socket calls
    BluetoothRequestHandler *-- BluetoothManager
```

- `MessageDispatcher` is given the transport provider by `app_main`, calls its `Setup`, and
  creates the three request handlers.  `QueueMessageForEsp32` routes a whole request to a
  handler by its interface; `QueueMessageForStm32` hands a response or event to the
  transport.
- `TransportProviderBase` holds the queue of messages waiting for the STM32 (static, so
  there is one) and sends the UART control signals.  `SpiTransportProvider` runs the SPI
  link.
- `RequestHandlerBase` gives each handler a FreeRTOS queue and a task that takes requests
  from it and calls the handler's `DispatchRequest`.  The handlers share one dispatcher,
  held in a static.  The WiFi and Bluetooth handlers are singletons.
- The mocks stand in for the dispatcher and the transport in the tests; see
  [Testing](Testing.md#using-mock-classes).

How a request travels through these, and how the STM32 collects the response, is shown in
[Communications Overview](CommunicationsOverview.md#a-request-and-its-response).

## Threading Model

The system uses FreeRTOS threading:

1. **Main Task**: Entry point, creates the message dispatcher, then returns from `app_main`, which ends the task
2. **SPI Task**: Runs the SPI state machine: receives packets, acknowledges them, and passes whole requests to the dispatcher, which routes them in this task (there is no dispatcher task of its own)
3. **SPI Synchronisation Task**: Sends the `+++RDY` and `+++SIR` control signals to the STM32
4. **Request Handler Tasks**: The WiFi, Bluetooth and System handlers each take requests from their own queue
5. **Thread Pool**: Worker threads for requests that would block a handler task, such as socket calls
6. **Diagnostics Task**: Takes the diagnostic snapshots, when `CONFIG_MEADOW_DIAGNOSTICS_PERIOD_MS` is not 0

## Message Processing Pipeline

1. **Receive**: SPI task receives message from STM32
2. **Validate**: Check the message structure against the bytes received (`Encoders::PacketIsWellFormed`), then verify the CRC. The two are independent: the CRC shows transmission integrity only, so the structure checks never depend on it (see `MessageFormat.md`)
3. **Parse**: Extract header and payload
4. **Route**: Message dispatcher determines target subsystem
5. **Handle**: Appropriate handler processes the message
6. **Respond**: Handler queues response back to SPI
7. **Send**: SPI task transmits response to STM32

## Key Design Patterns

### Request-Response Pattern
Clients send requests and receive responses. Each request has a unique message ID for correlation.

### Event-Driven Architecture
Subsystems generate events (e.g., WiFi disconnected, Bluetooth notification) that are sent back to STM32.

### Handler Pattern
Each subsystem implements a request handler that processes its specific message types.

### Factory Pattern
Bluetooth services and characteristics are created through factory methods.

### Observer Pattern
WiFi and Bluetooth event handlers register callbacks for system events.

## Build System

The project uses CMake and ESP-IDF's build system:

- **CMakeLists.txt**: Defines components and dependencies
- **idf_component.yml**: Component metadata and version info
- **build.sh**: User-friendly build script with options
- **Makefile**: Legacy build support (ESP-IDF also supports this)

## Configuration and Customization

### Partition Table
`partitions.csv` (release) and `partitions-develop.csv` (`--develop` and the tests) define the flash memory layout:
- Bootloader
- Partition table
- Non-volatile storage (NVS)
- PHY initialisation data
- Application (`factory`)
- Core dump
- File system (LittleFS)

There are no OTA update slots: the managed application performs updates and rewrites the `factory` partition in place.  See [Firmware Updates](FirmwareUpdate.md).

### SDK Configuration
- `sdkconfig.defaults`: Default settings
- `sdkconfig.develop`: Development-specific overrides (`--develop` and the tests)
- `sdkconfig.sysview`, `sdkconfig.heaptrace`: Tracing overrides (`--sysview`, `--heaptrace`)
- `sdkconfig`: Current active configuration (generated)

## Testing Architecture

Tests follow the same component structure:

```
components/F7Services/test/
├── Test<Area>.cpp          # The tests, one file per area (TestWiFi.cpp, TestBluetooth.cpp, ...)
├── Test<Area>Helpers.*     # Setup and request sequences shared within an area
├── TestHarness.*           # Dispatcher lifetime, send a request and wait for the response
├── TestAssertions.hpp      # Message header assertions
├── MockMessageDispatcher   # Mock implementations
└── MockTransportProvider
```

Tests use:
- **Unity Framework**: For assertions and test management
- **Mock Classes**: To isolate units under test
- **Friend Classes**: To access private methods

## Dependency Graph

```
main
  ↓
F7Services (all)
  ├─ Messaging (core)
  │   ├─ TransportProviderBase
  │   └─ RequestHandlerBase
  │
  ├─ WiFi (depends on Messaging)
  │
  ├─ Bluetooth (depends on Messaging)
  │
  └─ System (depends on Messaging)
      ├─ FileSystem
      ├─ NvsManager
      └─ ThreadPool
```

## Performance Considerations

1. **Memory**: Limited heap (~320 KB available after system overhead)
2. **SPI**: 4092-byte transaction limit (hardware constraint)
3. **Threading**: Careful thread management to avoid stack overflow
4. **Event Handling**: Asynchronous processing to prevent blocking

## Future Extensions

The modular architecture allows easy addition of new subsystems:

1. Implement `RequestHandlerBase`
2. Create message handler in `MessageDispatcher`
3. Add message definitions to protocol
4. Create corresponding test module

## Related Documentation

- [Communication Overview](CommunicationsOverview.md)
- [Message Format](MessageFormat.md)
- [Building the System](Building.md)
- [Running Tests](Testing.md)

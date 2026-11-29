/**
 * @file Logging.hpp
 * @author Mark Stevens
 * @brief The Logging class provides the functionality necessary to setup and run the logging system.
 * @date 2019-01-24
 *
 * @copyright Copyright (c) 2019 Wilderness Labs
 */

#pragma once

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "soc/uart_struct.h"
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include "Gpio.hpp"

#include "SharedEnums.hpp"
#include "Esp32Messaging.hpp"

//
//  Trace and debug output macros.
//
#ifdef TRACE_MESSAGES

    #define TRACE_MESSAGE(format, ...) Logging::Information(COMPONENT_NAME, format, ##__VA_ARGS__)
    #define DEBUG_MESSAGE(format, ...) Logging::Debug(COMPONENT_NAME, format, ##__VA_ARGS__)
    #define ERROR_MESSAGE(format, ...) Logging::Error(COMPONENT_NAME, format, ##__VA_ARGS__)

    #define TRACE_MESSAGE_SPECIFY_COMPONENT(component_name, format, ...) Logging::Information(component_name, format, ##__VA_ARGS__)
    #define DEBUG_MESSAGE_SPECIFY_COMPONENT(component_name, format, ...) Logging::Debug(component_name, format, ##__VA_ARGS__)
    #define ERROR_MESSAGE_SPECIFY_COMPONENT(component_name, format, ...) Logging::Error(component_name, format, ##__VA_ARGS__)

    #define TRACE_HEX_BUFFER(buffer, length) Logging::HexBuffer(COMPONENT_NAME, buffer, length, ESP_LOG_INFO)
    #define DEBUG_HEX_BUFFER(buffer, length) Logging::HexBuffer(COMPONENT_NAME, buffer, length, ESP_LOG_DEBUG)
    #define ERROR_HEX_BUFFER(buffer, length) Logging::HexBuffer(COMPONENT_NAME, buffer, length, ESP_LOG_ERROR)

    #define TRACE_HEX_BUFFER_SPECIFY_COMPONENT(component_name, buffer, length) Logging::HexBuffer(component_name, buffer, length, ESP_LOG_INFO)
    #define DEBUG_HEX_BUFFER_SPECIFY_COMPONENT(component_name, buffer, length) Logging::HexBuffer(component_name, buffer, length, ESP_LOG_DEBUG)
    #define ERROR_HEX_BUFFER_SPECIFY_COMPONENT(component_name, buffer, length) Logging::HexBuffer(component_name, buffer, length, ESP_LOG_ERROR)

#else

    //
    //  Without TRACE_MESSAGES the call is kept in a discarded if constexpr, so no code or
    //  strings are generated but the arguments are still compiled.  Expanding to nothing
    //  instead leaves branches that differ only in their trace message identical, which
    //  clang-tidy reports as bugprone-branch-clone, and lets a trace call that names a
    //  variable since renamed or removed go unnoticed until a --tracemessages build.
    //
    //  clang-format is off for the definitions: it would put each brace on its own line,
    //  with the continuation backslashes out at the column limit.
    //
    // clang-format off
    #define TRACE_MESSAGE(format, ...) do { if constexpr (false) { Logging::Information(COMPONENT_NAME, format, ##__VA_ARGS__); } } while (false)
    #define DEBUG_MESSAGE(format, ...) do { if constexpr (false) { Logging::Debug(COMPONENT_NAME, format, ##__VA_ARGS__); } } while (false)
    #define ERROR_MESSAGE(format, ...) do { if constexpr (false) { Logging::Error(COMPONENT_NAME, format, ##__VA_ARGS__); } } while (false)

    #define TRACE_MESSAGE_SPECIFY_COMPONENT(component_name, format, ...) do { if constexpr (false) { Logging::Information(component_name, format, ##__VA_ARGS__); } } while (false)
    #define DEBUG_MESSAGE_SPECIFY_COMPONENT(component_name, format, ...) do { if constexpr (false) { Logging::Debug(component_name, format, ##__VA_ARGS__); } } while (false)
    #define ERROR_MESSAGE_SPECIFY_COMPONENT(component_name, format, ...) do { if constexpr (false) { Logging::Error(component_name, format, ##__VA_ARGS__); } } while (false)

    #define TRACE_HEX_BUFFER(buffer, length) do { if constexpr (false) { Logging::HexBuffer(COMPONENT_NAME, buffer, length, ESP_LOG_INFO); } } while (false)
    #define DEBUG_HEX_BUFFER(buffer, length) do { if constexpr (false) { Logging::HexBuffer(COMPONENT_NAME, buffer, length, ESP_LOG_DEBUG); } } while (false)
    #define ERROR_HEX_BUFFER(buffer, length) do { if constexpr (false) { Logging::HexBuffer(COMPONENT_NAME, buffer, length, ESP_LOG_ERROR); } } while (false)

    #define TRACE_HEX_BUFFER_SPECIFY_COMPONENT(component_name, buffer, length) do { if constexpr (false) { Logging::HexBuffer(component_name, buffer, length, ESP_LOG_INFO); } } while (false)
    #define DEBUG_HEX_BUFFER_SPECIFY_COMPONENT(component_name, buffer, length) do { if constexpr (false) { Logging::HexBuffer(component_name, buffer, length, ESP_LOG_DEBUG); } } while (false)
    #define ERROR_HEX_BUFFER_SPECIFY_COMPONENT(component_name, buffer, length) do { if constexpr (false) { Logging::HexBuffer(component_name, buffer, length, ESP_LOG_ERROR); } } while (false)
// clang-format on

#endif

/**
 *  @brief The Logging class provides the functionality necessary to setup and run the logging system.
 */
class Logging
{
private:
    /**
     *  @brief UART Port number for the logging output.
     */
    static const uart_port_t LOGGING_UART_PORT_NUMBER = UART_NUM_0;

    /**
     *  @brief Number of bytes in the Rx buffer.
     */
    static const int RX_BUFFER_SIZE = 1024;

    /**
     *  @brief Number of bytes in the Rx buffer.
     */
    static const int TX_BUFFER_SIZE = 1024;

    /**
     * @brief Test access to the log destination (issue #356).
     */
    friend class TestLogging;

    /**
     * @brief Where the log messages are going now: one of Esp32LogDestination.
     */
    static uint8_t _destination;

    /**
     * @brief UDP port the log messages are sent to when the destination is UDP.
     */
    static uint16_t _udpPort;

    /**
     * @brief Socket the log messages are sent on when the destination is UDP, -1 if there is none.
     */
    static int _udpSocket;

    /**
     * @brief Address the UDP log messages are sent to, in network byte order: broadcast unless a test changes it.
     */
    static uint32_t _udpAddress;

    /**
     * @brief The function that wrote log messages before the UDP one was put in front of it.
     */
    static vprintf_like_t _previousLogOutput;

    /**
     * @brief Guards the buffer a UDP log message is formatted in.
     */
    static SemaphoreHandle_t _udpMutex;

    /**
     * @brief Largest log message sent in one UDP datagram; a longer one is cut.
     */
    static const int UDP_LOG_MESSAGE_SIZE = 256;

    /**
     * @brief Buffer a UDP log message is formatted in.
     */
    static char _udpBuffer[UDP_LOG_MESSAGE_SIZE];

    /**
     * @brief Largest log message, terminator included, that the level methods write; a longer one is cut.
     */
    static const int LOG_MESSAGE_SIZE = 256;

    /**
     * @brief Longest a level method waits for another task to finish with the message buffer, in milliseconds.
     */
    static const uint32_t MESSAGE_MUTEX_WAIT_MS = 1000;

    /**
     * @brief Buffer the level methods format a message in, guarded by MessageMutex.
     */
    static char _messageBuffer[LOG_MESSAGE_SIZE];

    /**
     * @brief The mutex guarding the message buffer, made the first time it is wanted.
     */
    static SemaphoreHandle_t MessageMutex();

    /**
     * @brief The colour and the letter that mark a log message of a level.
     */
    static void LevelMarkers(esp_log_level_t level, const char *&colour, char &letter);

    /**
     * @brief Write a log message in pieces, without a buffer, when the message buffer cannot be had.
     */
    static void WriteInPieces(esp_log_level_t level, const char *component, const char *format, va_list arguments);

    /**
     * @brief Format a log message and write it at the level given.
     */
    static void Write(esp_log_level_t level, const char *component, const char *format, va_list arguments);

    /**
     * @brief Set the log level of a component, or of every component in a named group.
     */
    static bool SetComponentLogging(const char *component, esp_log_level_t level);

    /**
     * @brief Turn logging on for the specified component.
     */
    static bool TurnLoggingOn(const char *component);

    /**
     * @brief Turn logging off for every component the configuration can turn on.
     */
    static void TurnAllLoggingOff();

    /**
     * @brief Start sending the log messages over UDP as well as writing them out as before.
     */
    static StatusCodes::StatusCodes StartUdpLogging(uint16_t port);

    /**
     * @brief Stop sending the log messages over UDP and put back the output that was there before.
     */
    static void StopUdpLogging();

    /**
     * @brief The log output function while UDP logging is on.
     */
    static int UdpLogOutput(const char *format, va_list arguments);

#ifdef CONFIG_MEADOW_SYSVIEW
    /**
     * @brief The function that wrote log messages before they were sent to SystemView, nullptr when they are not.
     */
    static vprintf_like_t _outputBeforeSystemView;

    /**
     * @brief Send the log messages to the SystemView trace instead of the UART.
     */
    static void StartSystemViewLogging();

    /**
     * @brief Stop sending the log messages to SystemView and put back the output that was there before.
     */
    static void StopSystemViewLogging();
#endif

public:
    /**
     *  @brief Name of the component / task.
     */
    static const char *COMPONENT_NAME;

    /**
     *  @brief Default constructor for the logging system.
     */
    Logging();

    /**
     *  @brief Default destructor for the logging system.
     */
    ~Logging() = default;

    /**
     * @brief Setup this class.
     */
    static void Setup();

    /**
     * @brief Write an error message for a component.
     */
    static void Error(const char *component, const char *format, ...) __attribute__((format(printf, 2, 3)));

    /**
     * @brief Write a warning message for a component.
     */
    static void Warning(const char *component, const char *format, ...) __attribute__((format(printf, 2, 3)));

    /**
     * @brief Write an information message for a component.
     */
    static void Information(const char *component, const char *format, ...) __attribute__((format(printf, 2, 3)));

    /**
     * @brief Write a debug message for a component.
     */
    static void Debug(const char *component, const char *format, ...) __attribute__((format(printf, 2, 3)));

    /**
     * @brief Write a verbose message for a component.
     */
    static void Verbose(const char *component, const char *format, ...) __attribute__((format(printf, 2, 3)));

    /**
     * @brief Write a buffer for a component as hexadecimal, at the level given.
     */
    static void HexBuffer(const char *component, const void *buffer, uint16_t length, esp_log_level_t level);

    /**
     * @brief Configure the logging system.
     */
    static StatusCodes::StatusCodes Configure(const char *components, uint32_t interface, uint32_t udpPort);

    /**
     *  @brief Translate the ESP-IDF error codes into StatusCodes.
     */
    static StatusCodes::StatusCodes TranslateEspErrorCode(esp_err_t);

    /**
     *  @brief Convert a message type into a meaningful string.
     */
    static const char *MessageTypeName(uint8_t type);

    /**
     *  @brief Convert the interface enum (Esp32Interfaces) from an interface type into a string name.
     */
    static const char *InterfaceName(uint32_t interface);

    /**
     *  @brief Convert the request enum into a WiFi message name.
     */
    static const char *WiFiFunctionName(uint32_t function);

    /**
     *  @brief Convert the request enum into a System message name.
     */
    static const char *SystemFunctionName(uint32_t function);

    /**
     *  @brief Convert the request enum into a Bluetooth message name.
     */
    static const char *BluetoothFunctionName(uint32_t function);

    /**
     *  @brief Convert the request enum into a Transport message name.
     */
    static const char *TransportFunctionName(uint32_t function);

    /**
     *  @brief Convert the specified function ID into a string name.  The function name will vary between the interfaces.
     */
    static const char *FunctionName(uint32_t interface, uint32_t function);

    /**
     *  @brief Convert a status code into a meaningful name.
     */
    static const char *StatusCodeName(uint32_t code);

    /**
     *  @brief Decode the message structure and output the components.
     */
    static void DumpMessage(const char *componentName, const Message *message);
};

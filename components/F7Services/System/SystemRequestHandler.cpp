/**
 * @file SystemRequestHandler.cpp
 * @author Mark Stevens
 * @brief Implementation of the SystemRequestHandler class.
 * @date 2019-02-03
 *
 * @copyright Copyright (c) 2019 Wilderness Labs
 */

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_sleep.h"

#include "Globals.hpp"
#include "Esp32Messaging.hpp"
#include "RequestHandlerBase.hpp"
#include "SharedEnums.hpp"
#include "Encoders.hpp"
#include "SystemRequestHandler.hpp"
#include "MessageDispatcher.hpp"
#include "Exceptions/MultipleInstancesException.hpp"
#include "WiFiRequestHandler.hpp"
#include "BluetoothRequestHandler.hpp"
#include "Mapping.hpp"
#include "version.h"
#include "CoreDump.hpp"
#include "Diagnostics.hpp"
#include "Heap.hpp"
#include "Utils.hpp"
#include "MutexLock.hpp"
#include "Logging.hpp"

/*
 * ----------------------------------------------------------------------------
 *
 *               Initialise class level static variables.
 *
 * ----------------------------------------------------------------------------
 */

/**
 *  @brief Name of the FreeRTOS component / task for the System task.
 */
const char *SystemRequestHandler::COMPONENT_NAME = "System";

/**
 *  @brief Determine if this class is instantiated already (i.e. this should be a singleton).
 */
bool SystemRequestHandler::_instantiated = false;

/**
 *  @brief Default value for _maximumMessageQueueLength.
 */
uint32_t SystemRequestHandler::_maximumMessageQueueLength = 10;

/**
 *  @brief Name of the NVS namespace holding the configuration values.
 */
const char *SystemRequestHandler::_configurationName = "Meadow";

/**
 *  @brief Name of the key holding the _maximumMessageQueueLength value.
 */
const char *SystemRequestHandler::MAXIMUM_MESSAGE_QUEUE_LENGTH_NAME = "MaxQueueLen";

/**
 *  @brief Name of the device on the network.
 */
char *SystemRequestHandler::_deviceName = nullptr;

/**
 *  @brief Name of the storage in NVS holding the device name on the network.
 */
const char *SystemRequestHandler::DEVICE_NAME_NAME = "DeviceName";

/**
 *  @brief Name used for the device on the network when NVS does not hold one.
 */
static const char *DEVICE_NAME_DEFAULT_VALUE = "MeadowF7";

/*
 * ----------------------------------------------------------------------------
 *
 *                  Constructors and destructors.
 *
 * ----------------------------------------------------------------------------
 */

/**
 *  @brief Default constructor for the system request handler class.
 */
SystemRequestHandler::SystemRequestHandler()
{
    if (_instantiated)
    {
        throw MultipleInstancesException();
    }
    _instantiated = true;
}

/**
 *  @brief Initialise a new System Request handler object.
 *
 *  @param messageDispatcher
 *      Message dispatcher object that will deal with and communication between the ESP32 and the STM32.
 */
SystemRequestHandler::SystemRequestHandler(IMessageDispatcher *messageDispatcher) : SystemRequestHandler()
{
    //
    //  Get configuration from NVS.
    //
    _maximumMessageQueueLength = GetConfigurationValue(MAXIMUM_MESSAGE_QUEUE_LENGTH_NAME, _maximumMessageQueueLength);
    //
    //  GetConfigurationValue always returns a copy on the heap, of the stored name or of the
    //  default, so _deviceName always owns what it holds and is safe to release later.  It
    //  is nullptr only if memory ran out.
    //
    {
        MutexLock lock(DeviceNameMutex());
        _deviceName = const_cast<char *>(GetConfigurationValue(DEVICE_NAME_NAME, DEVICE_NAME_DEFAULT_VALUE));
    }
    _messageDispatcher = messageDispatcher;

    _fileSystem = new FileSystem(_messageDispatcher);
    _fileSystem->Setup();
    _coreDump = new CoreDump(_messageDispatcher);

#if CONFIG_MEADOW_DIAGNOSTICS_PERIOD_MS > 0
    Diagnostics::Setup(CONFIG_MEADOW_DIAGNOSTICS_PERIOD_MS);
#endif
#ifdef CONFIG_HEAP_TRACING_TOHOST
    Heap::Setup();
#endif
}

/**
 *  @brief Default destructor for the system request handler class.
 */
SystemRequestHandler::~SystemRequestHandler()
{
    {
        MutexLock lock(DeviceNameMutex());
        Utils::DeleteAndNullifyPointer(_deviceName);
    }

    //
    //  The file system unmounts the partition as it goes, so releasing it here is what
    //  stops a handler built afterwards mounting the same partition a second time.
    //
    delete _fileSystem;
    _fileSystem = nullptr;
    delete _coreDump;
    _coreDump = nullptr;

    //
    //  ADC1 is only configured when a battery level is asked for, so both handles can
    //  still be null.
    //
    if (_adc1CalibrationHandle != nullptr)
    {
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
        adc_cali_delete_scheme_line_fitting(_adc1CalibrationHandle);
#else
        adc_cali_delete_scheme_curve_fitting(_adc1CalibrationHandle);
#endif
        _adc1CalibrationHandle = nullptr;
    }
    if (_adc1Handle != nullptr)
    {
        adc_oneshot_del_unit(_adc1Handle);
        _adc1Handle = nullptr;
    }

    //
    //  Production creates this object once and never destroys it, so this only matters to
    //  the tests.  The constructor rejects a second instance by throwing and nothing
    //  catches that, so an object that is discarded has to hand the guard back or the
    //  next construction aborts the board.
    //
    //  The task and the message queue belong to RequestHandlerBase, which releases
    //  neither, so a handler must not be discarded while its task is running.
    //
    _instantiated = false;
}

/*
 * ----------------------------------------------------------------------------
 *
 *                           Getters and setters.
 *
 * ----------------------------------------------------------------------------
 */

/**
 *  @brief Get the maximum length of a message queue.
 *
 *  @return
 *      Current value for the maximum length of the message queues.
 */
uint32_t SystemRequestHandler::GetMaximumMessageQueueLength()
{
    return (_maximumMessageQueueLength);
}

/**
 *  @brief Get a pointer to the shared threadpool.
 *
 *  Constructs the pool on first use, so construction happens after app_main() has
 *  run Logging::Setup() and any failure is a catchable ThreadPoolException rather
 *  than an unreportable throw during static initialisation.
 *
 *  The pool is held in a function-local static, whose initialisation C++ guarantees
 *  runs exactly once even when several tasks call this at the same time (ESP-IDF
 *  implements the guard with a FreeRTOS lock).  A null check followed by new could
 *  build two pools if two tasks raced to the first call.  If construction throws, the
 *  static is left uninitialised and the next call tries again.
 */
ThreadPool *SystemRequestHandler::SharedThreadPool()
{
    static auto * const threadPool = new ThreadPool();
    return (threadPool);
}

/**
 *  @brief Set the maximum length of the message queues.
 *
 *  Note that changes to this value will not take place until the next
 *  time the board is restarted.
 *
 *  @param value
 *      New length for the message queues.
 */
StatusCodes::StatusCodes SystemRequestHandler::SetMaximumMessageQueueLength(uint32_t value)
{
    StatusCodes::StatusCodes result = StatusCodes::Failure;
    if (_maximumMessageQueueLength == value)
    {
        result = StatusCodes::CompletedOk;
    }
    else
    {
        if (SetConfigurationValue(MAXIMUM_MESSAGE_QUEUE_LENGTH_NAME, value) == NvsManager::ErrorCodes::Ok)
        {
            _maximumMessageQueueLength = value;
            result = StatusCodes::CompletedOk;
        }
    }
    return (result);
}

/**
 *  @brief Mutex guarding _deviceName.
 *
 *  A function-local static is created exactly once, on first use, even when several tasks
 *  get here at the same time, so no caller depends on the handler having been constructed.
 *
 *  @returns
 *      The device name mutex.
 */
SemaphoreHandle_t SystemRequestHandler::DeviceNameMutex()
{
    static const SemaphoreHandle_t mutex = Utils::RequireCreated(xSemaphoreCreateMutex(), "the device name mutex");
    return (mutex);
}

/**
 *  @brief Get a copy of the device name.
 *
 *  A copy is returned rather than the stored pointer, as SetDeviceName can release the
 *  stored name on another task at any time (issue #168).
 *
 *  @returns
 *      Copy of the device name, empty if none is held.
 */
std::string SystemRequestHandler::GetDeviceName()
{
    MutexLock lock(DeviceNameMutex());
    return ((_deviceName == nullptr) ? std::string() : std::string(_deviceName));
}

/**
 *  @brief Set the device name.
 *
 *  @param value
 *      New name for the device.
 *
 *  @returns
 *      StatusCodes::Completed on success, StatusCodes::EspOutOfMemory if the name cannot be
 *      copied, StatusCodes::Failure if there is another problem.
 */
StatusCodes::StatusCodes SystemRequestHandler::SetDeviceName(const char *value)
{
    //
    //  Held for the comparison, the NVS write and the swap, so no reader copies the old
    //  name while it is being released.
    //
    MutexLock lock(DeviceNameMutex());
    StatusCodes::StatusCodes result = StatusCodes::Failure;
    if ((_deviceName != nullptr) && (strcmp(value, _deviceName) == 0))
    {
        result = StatusCodes::CompletedOk;
    }
    else
    {
        //
        //  Copied before NVS is written: if memory runs out, neither NVS nor the name held
        //  here changes, so the two cannot disagree.
        //
        char *copy = Utils::DuplicateString(value);
        if (copy == nullptr)
        {
            result = StatusCodes::EspOutOfMemory;
        }
        else
        {
            if (SystemRequestHandler::SetConfigurationValue(DEVICE_NAME_NAME, value) == NvsManager::ErrorCodes::Ok)
            {
                Utils::DeleteAndNullifyPointer(_deviceName);
                _deviceName = copy;
                result = StatusCodes::CompletedOk;
            }
            else
            {
                Utils::DeleteAndNullifyPointer(copy);
            }
        }
    }
    return (result);
}

/*
 * ----------------------------------------------------------------------------
 *
 *                           Methods
 *
 * ----------------------------------------------------------------------------
 */

/**
 *  @brief Setup the system request handler.
 */
void SystemRequestHandler::Setup()
{
    RequestHandlerBase::Setup();
    Utils::RequireTaskCreated(xTaskCreate(Task, COMPONENT_NAME, TASK_STACK_SIZE, this, PRIORITY_SYSTEM_TASK, &_taskHandle), "the System task");
}

/**
 *  @brief Get a string configuration value.
 *
 *  Get a value from NVS, or the default value if none is stored under the name.
 *
 *  @param name
 *      Name of the configuration value to read from NVS.
 *
 *  @param defaultValue
 *      Default value to be used if the value is not found, may be nullptr.
 *
 *  @returns
 *      A copy on the heap that the caller owns and must release with
 *      Utils::DeleteAndNullifyPointer: the stored value, or a copy of defaultValue if no
 *      value is stored.  nullptr if no value is stored and defaultValue is nullptr, or if
 *      memory runs out.  The result is never defaultValue itself, so a caller never has to
 *      work out whether it may release what it was given (issue #306).
 */
const char *SystemRequestHandler::GetConfigurationValue(const char *name, const char *defaultValue)
{
    return (NvsManager::GetValue(_configurationName, name, defaultValue));
}

/**
 *  @brief Set a string configuration value.
 *
 *  Store a string value in NVS
 *
 *  @param name
 *      Name of the configuration value to set in NVS.
 *
 *  @param value
 *      Value to be stored.
 *
 *  @returns
 *      Error code indicating success or failure status.
 */
NvsManager::ErrorCodes SystemRequestHandler::SetConfigurationValue(const char *name, const char *value)
{
    return (NvsManager::SetValue(_configurationName, name, value));
}

/**
 *  @brief Get an unsigned integer configuration value.
 *
 *  Get a value from NVS.  If a value with the specified name cannot be found
 *  then the default value is returned and the default value is written to
 *  NVS.
 *
 *  @param name
 *      Name of the configuration value to read from NVS.
 *
 *  @param value
 *      Default value to be used if the value is not found.
 *
 *  @returns
 *      Current boolean value or the default value if a value could not be found.
 */
uint32_t SystemRequestHandler::GetConfigurationValue(const char *name, const uint32_t defaultValue)
{
    return (NvsManager::GetValue(_configurationName, name, defaultValue));
}

/**
 *  @brief Set an unsigned integer configuration value.
 *
 *  Set an unsigned integer value in NVS
 *
 *  @param name
 *      Name of the configuration value to set in NVS.
 *
 *  @param value
 *      Value to be set.
 *
 *  @returns
 *      Error code indicating success or failure status.
 */
NvsManager::ErrorCodes SystemRequestHandler::SetConfigurationValue(const char *name, const uint32_t value)
{
    return (NvsManager::SetValue(_configurationName, name, value));
}

/**
 *  @brief Get an integer configuration value.
 *
 *  Get a value from NVS.  If a value with the specified name cannot be found
 *  then the default value is returned and the default value is written to
 *  NVS.
 *
 *  @param name
 *      Name of the configuration value to read from NVS.
 *
 *  @param defaultValue
 *      Default value to be used if the value is not found.
 *
 *  @returns
 *      Current boolean value or the default value if a value could not be found.
 */
int SystemRequestHandler::GetConfigurationValue(const char *name, const int32_t defaultValue)
{
    return (NvsManager::GetValue(_configurationName, name, defaultValue));
}

/**
 *  @brief Set an integer configuration value.
 *
 *  Set an integer value in NVS
 *
 *  @param name
 *      Name of the configuration value to set in NVS.
 *
 *  @param value
 *      Value to be set.
 *
 *  @returns
 *      Error code indicating success or failure status.
 */
NvsManager::ErrorCodes SystemRequestHandler::SetConfigurationValue(const char *name, const int32_t value)
{
    return (NvsManager::SetValue(_configurationName, name, value));
}

/**
 *  @brief Get a byte configuration value.
 *
 *  Get a value from NVS.  If a value with the specified name cannot be found
 *  then the default value is returned and the default value is written to
 *  NVS.
 *
 *  @param name
 *      Name of the configuration value to read from NVS.
 *
 *  @param defaultValue
 *      Default value to be used if the value is not found.
 *
 *  @returns
 *      Current boolean value or the default value if a value could not be found.
 */
uint8_t SystemRequestHandler::GetConfigurationValue(const char *name, const uint8_t defaultValue)
{
    return (NvsManager::GetValue(_configurationName, name, defaultValue));
}

/**
 *  @brief Set a byte configuration value.
 *
 *  Set a byte value in NVS
 *
 *  @param name
 *      Name of the configuration value to set in NVS.
 *
 *  @param value
 *      Value to be set.
 *
 *  @returns
 *      Error code indicating success or failure status.
 */
NvsManager::ErrorCodes SystemRequestHandler::SetConfigurationValue(const char *name, const uint8_t value)
{
    return (NvsManager::SetValue(_configurationName, name, value));
}

/**
 *  @brief Get a boolean configuration value.
 *
 *  Get a value from NVS.  If a value with the specified name cannot be found
 *  then the default value is returned and the default value is written to
 *  NVS.
 *
 *  @param name
 *      Name of the configuration value to read from NVS.
 *
 *  @param defaultValue
 *      Default value to be used if the value is not found.
 *
 *  @returns
 *      Current boolean value or the default value if a value could not be found.
 */
bool SystemRequestHandler::GetConfigurationValue(const char *name, const bool defaultValue)
{
    return (NvsManager::GetValue(_configurationName, name, defaultValue));
}

/**
 *  @brief Set a boolean configuration value.
 *
 *  Set a boolean value in NVS
 *
 *  @param name
 *      Name of the configuration value to set in NVS.
 *
 *  @param value
 *      Value to be set.
 *
 *  @returns
 *      Error code indicating success or failure status.
 */
NvsManager::ErrorCodes SystemRequestHandler::SetConfigurationValue(const char *name, const bool value)
{
    return (NvsManager::SetValue(_configurationName, name, value));
}

/**
 *  @brief Populate the config object with system configuration data.
 *
 *  @param config
 *      Pointer to the Esp32Messaging::SystemConfiguration to be populated.
 *
 *  @param defaultAccessPoint
 *      Storage for a copy of the default access point, which config->DefaultAccessPoint
 *      points into, so it has to outlive config.  The stored value can be replaced from
 *      another task at any time, so config cannot point at it directly.
 *
 *  @param deviceName
 *      Storage for a copy of the device name, which config->DeviceName points into, for
 *      the same reason.
 */
void SystemRequestHandler::PopulateConfiguration(Esp32Messaging::SystemConfiguration *config, std::string &defaultAccessPoint, std::string &deviceName)
{
    TRACE_MESSAGE("PopulateConfiguration: Enter");

    memset(config, 0, sizeof(Esp32Messaging::SystemConfiguration));
    esp_reset_reason_t resetReason = esp_reset_reason();
    Mapping::GetStmValue(Mapping::ResetReasons, resetReason, reinterpret_cast<int8_t *>(&config->ResetReason));
    //
    //  The STM32 holds the queue length in a single byte, so a longer queue than that
    //  cannot be reported even though it can be set.
    //
    config->MaximumMessageQueueLength = static_cast<uint8_t>(GetMaximumMessageQueueLength());
    config->Antenna = WiFiRequestHandler::GetAntenna();
    config->MaximumRetryCount = static_cast<int32_t>(WiFiRequestHandler::GetMaximumRetryCount());
    defaultAccessPoint = WiFiRequestHandler::GetDefaultAccessPoint();
    config->DefaultAccessPoint = const_cast<char *>(defaultAccessPoint.c_str());
    deviceName = GetDeviceName();
    config->DeviceName = deviceName.empty() ? nullptr : const_cast<char *>(deviceName.c_str());
    config->VersionMajor = g_application_version.major;
    config->VersionMinor = g_application_version.minor;
    config->VersionRevision = g_application_version.revision;
    config->VersionBuild = g_application_version.build;
    config->BuildDay = g_application_version.day;
    config->BuildMonth = g_application_version.month;
    config->BuildYear = g_application_version.year;
    config->BuildHour = g_application_version.hour;
    config->BuildMinute = g_application_version.minute;
    config->BuildSecond = g_application_version.second;
    config->BuildHash = g_application_version.hash;
    config->BuildBranchName = g_application_version.branch_name;
    WiFiRequestHandler::GetMacAddress(config->BoardMacAddress, WIFI_IF_STA);
    WiFiRequestHandler::GetMacAddress(config->SoftApMacAddress, WIFI_IF_AP);
    BluetoothRequestHandler::GetMacAddress(config->BluetoothMacAddress);

    TRACE_MESSAGE("PopulateConfiguration: Exit");
}

/**
 *  @brief Send the current system configuration as an interrupt message.
 *
 *  This method allows the system to send its configuration to the STM32 when the
 *  system first starts.
 */
void SystemRequestHandler::SendConfigurationAsInterruptMessage()
{
    TRACE_MESSAGE("SendConfigurationAsInterruptMessage: Enter");

    Esp32Messaging::SystemConfiguration config = {};
    std::string defaultAccessPoint;
    std::string deviceName;
    PopulateConfiguration(&config, defaultAccessPoint, deviceName);

    auto *message = static_cast<Message *>(pvPortMalloc(sizeof(Message)));
    if (message == nullptr)
    {
        ERROR_MESSAGE("SendConfigurationAsInterruptMessage: cannot allocate the message, the configuration is not sent.");
        return;
    }
    memset(static_cast<void *>(message), 0, sizeof(Message));
    message->Interface = Esp32Interfaces::System;
    message->MessageType = MessageTypes::Event;
    message->MessageID = _messageDispatcher->GetNextMessageID();
    message->StatusCode = StatusCodes::CompletedOk;
    message->PayloadLength = Encoders::EncodedSystemConfigurationBufferSize(&config);
    message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
    if ((message->Payload == nullptr) || !Encoders::EncodeSystemConfiguration(&config, message->Payload, message->PayloadLength))
    {
        message->DeletePayload();
        message->StatusCode = StatusCodes::Failure;
    }
    _messageDispatcher->QueueMessageForStm32(message);
    TRACE_MESSAGE("SendConfigurationAsInterruptMessage: Exit");
}

/**
 *  @brief Get the configuration for the system.
 *
 *  @param request
 *      Message requesting the system configuration.
 */
void SystemRequestHandler::GetConfiguration(Message * const request)
{
    TRACE_MESSAGE("GetConfiguration: Enter");
    Esp32Messaging::SystemConfiguration config = {};
    std::string defaultAccessPoint;
    std::string deviceName;
    PopulateConfiguration(&config, defaultAccessPoint, deviceName);

    request->DeletePayload();
    request->PayloadLength = Encoders::EncodedSystemConfigurationBufferSize(&config);
    request->Payload = static_cast<uint8_t *>(pvPortMalloc(request->PayloadLength));
    request->MessageType = MessageTypes::Response;
    request->StatusCode = StatusCodes::CompletedOk;
    if ((request->Payload == nullptr) || !Encoders::EncodeSystemConfiguration(&config, request->Payload, request->PayloadLength))
    {
        request->DeletePayload();
        request->StatusCode = StatusCodes::Failure;
    }
    _messageDispatcher->QueueMessageForStm32(request);
    TRACE_MESSAGE("GetConfiguration: Exit");
}

/**
 * @brief Check that a buffer holds a NUL terminator within a given number of bytes.
 *
 * @param buffer
 *      Buffer to search.  May be nullptr, in which case the result is false.
 *
 * @param length
 *      Number of bytes available in buffer.
 *
 * @returns
 *      true if a NUL byte was found within the first length bytes of buffer.
 */
bool SystemRequestHandler::ContainsNulTerminator(const uint8_t * const buffer, const uint32_t length)
{
    return ((buffer != nullptr) && (memchr(buffer, 0, length) != NULL));
}

/**
 *  @brief Set a single configuration value.
 *
 *  @param request
 *      Message containing the new configuration value.
 */
void SystemRequestHandler::SetConfigurationItem(Message * const request)
{
    TRACE_MESSAGE("SetConfigurationItem: Enter");

    static constexpr uint32_t MINIMUM_CONFIGURATION_VALUE_PAYLOAD_SIZE = 8;

    bool invalidPayload = ((request->Payload == nullptr) || (request->PayloadLength < MINIMUM_CONFIGURATION_VALUE_PAYLOAD_SIZE));
    if (!invalidPayload)
    {
        //
        //  The length is sent by the STM32 and describes the bytes that follow it in the
        //  same message.  Every item below reads those bytes, so a length of zero leaves
        //  nothing to read and a length that runs past the end of the message would be
        //  copied out of memory the message does not own.  Both are refused here rather
        //  than being dereferenced further down.
        //
        const uint32_t valueLength = Encoders::ExtractUInt32(request->Payload + 4);
        invalidPayload = ((valueLength == 0) || (valueLength > (request->PayloadLength - MINIMUM_CONFIGURATION_VALUE_PAYLOAD_SIZE)));
    }

    if (invalidPayload)
    {
        request->DeletePayload();
        request->MessageType = MessageTypes::Response;
        request->StatusCode = StatusCodes::InvalidPacket;
        _messageDispatcher->QueueMessageForStm32(request);
        TRACE_MESSAGE("SetConfigurationItem: Exit - invalid payload");
        return;
    }

    bool malformed = false;
    Esp32Messaging::ConfigurationValue *value = Encoders::ExtractConfigurationValue(request->Payload, request->PayloadLength, &malformed);
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;
    if (value)
    {
        switch (value->Item)
        {
            case ConfigurationItems::Antenna:
                result = WiFiRequestHandler::SetAntenna(*value->Value);
                break;
            case ConfigurationItems::AutomaticallyReconnect:
                result = WiFiRequestHandler::SetAutomaticReconnect((*value->Value) == 1);
                break;
            case ConfigurationItems::AutomaticallyStartNetwork:
                result = WiFiRequestHandler::SetAutomaticallyStartNetwork((*value->Value) == 1);
                break;
            case ConfigurationItems::BoardMacAddress:
                result = WiFiRequestHandler::SetMacAddress(value->Value, WIFI_IF_STA);
                break;
            case ConfigurationItems::SoftApMacAddress:
                result = WiFiRequestHandler::SetMacAddress(value->Value, WIFI_IF_AP);
                break;
            case ConfigurationItems::DefaultApAndPassword:
                if (!ContainsNulTerminator(value->Value, value->ValueLength))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetDefaultAccessPoint(reinterpret_cast<char *>(value->Value));
                    if (result == StatusCodes::CompletedOk)
                    {
                        //
                        //  The access point name and the password are sent as two NUL-terminated
                        //  strings back to back.  The name has already been shown to have a
                        //  terminator within ValueLength, so the password starts at most at
                        //  ValueLength bytes in and cannot itself be checked with a negative
                        //  or overflowing length.
                        //
                        const uint32_t passwordOffset = static_cast<uint32_t>(strlen(reinterpret_cast<char *>(value->Value))) + 1;
                        if (!ContainsNulTerminator(value->Value + passwordOffset, value->ValueLength - passwordOffset))
                        {
                            result = StatusCodes::InvalidPacket;
                        }
                        else
                        {
                            result = WiFiRequestHandler::SetPassword(reinterpret_cast<char *>(value->Value + passwordOffset));
                        }
                    }
                }
                break;
            case ConfigurationItems::DeviceName:
                if (!ContainsNulTerminator(value->Value, value->ValueLength))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = SetDeviceName(reinterpret_cast<char *>(value->Value));
                }
                break;
            case ConfigurationItems::DnsServer:
                if (value->ValueLength < sizeof(uint32_t))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetDnsServer(*reinterpret_cast<uint32_t *>(value->Value));
                }
                break;
            case ConfigurationItems::StaticIpAddress:
                if (value->ValueLength < sizeof(uint32_t))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetIpAddress(*reinterpret_cast<uint32_t *>(value->Value));
                }
                break;
            case ConfigurationItems::SubNetMask:
                if (value->ValueLength < sizeof(uint32_t))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetSubNetMask(*reinterpret_cast<uint32_t *>(value->Value));
                }
                break;
            case ConfigurationItems::DefaultGateway:
                if (value->ValueLength < sizeof(uint32_t))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetDefaultGateway(*reinterpret_cast<uint32_t *>(value->Value));
                }
                break;
            case ConfigurationItems::MaximumMessageQueueLength:
                if (value->ValueLength < sizeof(uint32_t))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = SetMaximumMessageQueueLength(*reinterpret_cast<uint32_t *>(value->Value));
                }
                break;
            case ConfigurationItems::MaximumRetryCount:
                if (value->ValueLength < sizeof(uint32_t))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetMaximumRetryCount(*reinterpret_cast<uint32_t *>(value->Value));
                }
                break;
            case ConfigurationItems::UseDhcp:
                result = WiFiRequestHandler::SetUseDhcp((*value->Value) == 1);
                break;
            case ConfigurationItems::CountryCode:
                if (!ContainsNulTerminator(value->Value, value->ValueLength))
                {
                    result = StatusCodes::InvalidPacket;
                }
                else
                {
                    result = WiFiRequestHandler::SetCountryCode(reinterpret_cast<char *>(value->Value));
                }
                break;
            default:
                result = StatusCodes::UnknownConfigurationItem;
                break;
        }
    }
    else
    {
        result = malformed ? StatusCodes::InvalidPacket : StatusCodes::EspOutOfMemory;
    }
    Encoders::FreeConfigurationValue(&value);
    request->DeletePayload();
    request->MessageType = MessageTypes::Response;
    request->StatusCode = result;
    _messageDispatcher->QueueMessageForStm32(request);
    TRACE_MESSAGE("SetConfigurationItem: Exit");
}

/**
 *  @brief Put the system into deep sleep.
 *
 *  This is one of the few messages that will not send a response to the
 *  STM32.  The ESP32 will simply go to sleep with no wakeup sources and
 *  so the only way to wake up the ESP32 will be to reset the chip hence
 *  no need to dispose of any data in memory.
 *
 *  @param request
 *      Message requesting the ESP32 got to sleep.
 */
void SystemRequestHandler::DeepSleep(const Message * const request)
{
    TRACE_MESSAGE("DeepSleep: Enter");

    TRACE_MESSAGE("Turning off wireless devices.");
    WiFiRequestHandler::PrepareForDeepSleep();
    BluetoothRequestHandler::PrepareForDeepSleep();

    TRACE_MESSAGE("Entering deep sleep");
    esp_deep_sleep_start();

    TRACE_MESSAGE("DeepSleep: Exit");
}

/**
 * @brief Configure ADC1 for battery level monitoring.
 *
 * @note At the end of this method, _adcHandle will be set if the ADC has been initialised
 *       and _adcCalibrationHandle will be set if the calibration scheme has been created.
 */
void SystemRequestHandler::ConfigureADC1()
{
    TRACE_MESSAGE("ConfigureADC1: Enter");

    if (!_adc1Handle)
    {
        TRACE_MESSAGE("Initialising ADC1.");
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        adc_oneshot_unit_init_cfg_t adc_unit_config = {};
        adc_unit_config.unit_id = ADC_UNIT_1;
        if (adc_oneshot_new_unit(&adc_unit_config, &_adc1Handle) == ESP_OK)
        {
            adc_oneshot_chan_cfg_t adcChannelConfig = {};
            adcChannelConfig.bitwidth = ADC_BITWIDTH_DEFAULT;
            adcChannelConfig.atten = ADC_ATTEN_DB_12;
            if (adc_oneshot_config_channel(_adc1Handle, ADC_CHANNEL_7, &adcChannelConfig) == ESP_OK)
            {
                //
                //  The ESP32 calibrates by line fitting.  The ESP32-S3 (the emulator build)
                //  has only curve fitting, which is per channel.
                //
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
                adc_cali_line_fitting_config_t adcCalibrationConfig = {};
                adcCalibrationConfig.unit_id = ADC_UNIT_1;
                adcCalibrationConfig.atten = ADC_ATTEN_DB_12;
                adcCalibrationConfig.bitwidth = ADC_BITWIDTH_DEFAULT;
                if (adc_cali_create_scheme_line_fitting(&adcCalibrationConfig, &_adc1CalibrationHandle) != ESP_OK)
#else
                adc_cali_curve_fitting_config_t adcCalibrationConfig = {};
                adcCalibrationConfig.unit_id = ADC_UNIT_1;
                adcCalibrationConfig.chan = ADC_CHANNEL_7;
                adcCalibrationConfig.atten = ADC_ATTEN_DB_12;
                adcCalibrationConfig.bitwidth = ADC_BITWIDTH_DEFAULT;
                if (adc_cali_create_scheme_curve_fitting(&adcCalibrationConfig, &_adc1CalibrationHandle) != ESP_OK)
#endif
                {
                    TRACE_MESSAGE("Failed to create calibration scheme.");
                    _adc1CalibrationHandle = nullptr;
                }
            }
        }
        else
        {
            TRACE_MESSAGE("Failed to create ADC1 handle.");
            _adc1Handle = nullptr;
        }
    }

    TRACE_MESSAGE("ConfigureADC1: Exit");
}

/**
 *  @brief Get the voltage reading from the battery charging circuit.
 *
 *  Without a calibration scheme, adc_oneshot_read returns raw ADC counts rather than a
 *  voltage, and there is no way to convert one into the other here.  Reporting the count
 *  as though it were a voltage would be silently wrong rather than absent, so the request
 *  fails with BatteryLevelCannotBeRead instead (issue #308).
 *
 *  @param request
 *      Message requesting the battery level.
 */
void SystemRequestHandler::GetBatteryChargeLevel(Message * const message)
{
    TRACE_MESSAGE("GetBatteryChargeLevel: Enter");

    StatusCodes::StatusCodes result = StatusCodes::BatteryLevelCannotBeRead;
    ConfigureADC1();
    Esp32Messaging::IntegerResponse response = {};
    if (_adc1Handle && _adc1CalibrationHandle)
    {
        int rawData;
        int voltage;
        uint32_t averagedVoltage = 0;
        unsigned numberOfReadings = 0;
        for (int index = 0; index < 32; index++)
        {
            if (adc_oneshot_read(_adc1Handle, ADC_CHANNEL_7, &rawData) == ESP_OK)
            {
                if (adc_cali_raw_to_voltage(_adc1CalibrationHandle, rawData, &voltage) == ESP_OK)
                {
                    averagedVoltage += voltage;
                    numberOfReadings++;
                }
            }
        }
        if (numberOfReadings > 0)
        {
            result = StatusCodes::CompletedOk;
            averagedVoltage /= numberOfReadings;
            //
            //  The battery voltage will be twice the actual reading as the output from the battery is passed
            //  through a voltage divider.  This is necessary as the voltage can go as high as 4.2V which
            //  exceeds the tolerance of the ADC pins on the ESP32.
            //
            response.Result = static_cast<int32_t>(2 * averagedVoltage);
        }
        TRACE_MESSAGE("Averaged voltage: %" PRIi32 " mV", response.Result);
    }

    message->DeletePayload();
    message->PayloadLength = Encoders::EncodedIntegerResponseBufferSize(&response);
    message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
    if (message->Payload == nullptr)
    {
        message->PayloadLength = 0;
        result = StatusCodes::EspOutOfMemory;
    }
    else
    {
        Encoders::EncodeIntegerResponse(&response, message->Payload);
    }

    message->MessageType = MessageTypes::Response;
    message->StatusCode = result;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("GetBatteryChargeLevel: Exit");
}

/**
 *  @brief Process the logging configuration.
 *
 *  @param request
 *      Message containing the logging configuration.
 */
void SystemRequestHandler::LoggingConfiguration(Message *message)
{
    TRACE_MESSAGE("LoggingConfiguration: Enter");

    Esp32Messaging::LoggingConfiguration *config = Encoders::ExtractLoggingConfiguration(message->Payload, message->PayloadLength);

    if (config)
    {
        const StatusCodes::StatusCodes result = Logging::Configure(config->ComponentsToLog, config->Interface, config->UdpPort);
        Encoders::FreeLoggingConfiguration(&config);
        if (result != StatusCodes::CompletedOk)
        {
            //
            //  There is nobody waiting for an answer, so a request that could not be honoured is reported as
            //  an error event (issue #356).
            //
            ERROR_MESSAGE("LoggingConfiguration: The configuration was not applied, status %" PRIu32, static_cast<uint32_t>(result));
            RaiseEvent(Esp32Interfaces::System, SystemFunction::ErrorEvent, result);
        }
    }

    //
    //  Setting the logging configuration does not require a response.
    //
    Message::DeleteMessage(message);

    TRACE_MESSAGE("LoggingConfiguration: Exit");
}

/**
 *  @brief Process the log message.
 *
 *  @param request
 *      Message containing the log message.
 */
void SystemRequestHandler::LogMessage(Message *message)
{
    TRACE_MESSAGE("LogMessage: Enter");

    Esp32Messaging::LogMessage *logMessage = Encoders::ExtractLogMessage(message->Payload, message->PayloadLength);

    if (logMessage)
    {
        if (logMessage->Message)
        {
            TRACE_MESSAGE("LogMessage: (%" PRIu8 "), %s", logMessage->Level, logMessage->Message);
        }
        Encoders::FreeLogMessage(&logMessage);
    }

    //
    //  Log messages do not need to be acknowledged.
    //
    Message::DeleteMessage(message);

    TRACE_MESSAGE("LogMessage: Exit");
}

/**
 *  Dispatch the System request to the appropriate method in the class.
 *
 *  @param request
 *      Request to be processed.
 */
void SystemRequestHandler::DispatchRequest(Message *request)
{
    TRACE_MESSAGE("DispatchRequest: Enter");
    switch (request->Function)
    {
        case SystemFunction::GetConfiguration:
            GetConfiguration(request);
            break;
        case SystemFunction::SetConfigurationItem:
            SetConfigurationItem(request);
            break;
        case SystemFunction::DeepSleep:
            DeepSleep(request);
            break;
        case SystemFunction::GetBatteryChargeLevel:
            GetBatteryChargeLevel(request);
            break;
        case SystemFunction::FileSystemFormat:
            _fileSystem->Format(request);
            break;
        case SystemFunction::FileSystemWriteFile:
            _fileSystem->WriteFile(request);
            break;
        case SystemFunction::FileSystemReadFile:
            _fileSystem->ReadFile(request);
            break;
        case SystemFunction::FileSystemListFiles:
            _fileSystem->ListFiles(request);
            break;
        case SystemFunction::FileSystemDeleteFile:
            _fileSystem->DeleteFile(request);
            break;
        case SystemFunction::LoggingConfiguration:
            LoggingConfiguration(request);
            break;
        case SystemFunction::LogMessage:
            LogMessage(request);
            break;
        case SystemFunction::GetCoreDumpFragment:
            _coreDump->GetFragment(request);
            break;
        case SystemFunction::GetCoreDumpInformation:
            _coreDump->GetInformation(request);
            break;
        case SystemFunction::EraseCoreDump:
            _coreDump->Erase(request);
            break;
        default:
            TRACE_MESSAGE("DispatchRequest: Unknown System message received, function 0x%" PRIx32, request->Function);
            if (request->Payload != nullptr)
            {
                TRACE_HEX_BUFFER(request->Payload, request->PayloadLength);
            }
            RespondToUnknownFunction(request);
            break;
    }
    TRACE_MESSAGE("DispatchRequest: Exit");
}

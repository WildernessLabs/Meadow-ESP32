/**
 * @file WiFiRequestHandler.hpp
 * @author Mark Stevens
 * @brief Provide WiFi specific methods and properties.
 * @date 2019-02-03
 *
 * @copyright Copyright (c) 2019 Wilderness Labs
 */

#pragma once

#include <sdkconfig.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/dns.h"
#include "esp_wifi.h"

#include <atomic>
#include <map>
#include <string>

#include "MessageDispatcher.hpp"
#include "Esp32Messaging.hpp"
#include "RequestHandlerBase.hpp"
#include "SharedEnums.hpp"
#include "Encoders.hpp"
#include "Logging.hpp"
#include "ProgressiveDelay.hpp"

/**
 *  The following definitions are copied from the NuttX system as they
 *  have no analogy in ESP-IDF and hence no mapping is needed but we need
 *  a copy of these definitions in order to implement some of the networking
 *  functionality.
 */

/* Interface flag bits (for ioctl) */

#define IFF_DOWN (1 << 0)    /* Interface is down */
#define IFF_UP (1 << 1)      /* Interface is up */
#define IFF_RUNNING (1 << 2) /* Carrier is available */
#define IFF_IPv6 (1 << 3)    /* Configured for IPv6 packet (vs ARP or IPv4) */
#define IFF_NOARP (1 << 7)   /* ARP is not required for this packet */

/* Socket definitions (for ioctl) */

#define _SIOCBASE (0x0700) /* Socket ioctl commands */
#define _IOC(type, nr) ((type) | (nr))
#define _SIOC(nr) _IOC(_SIOCBASE, nr)

#define SIOCGIFADDR _SIOC(0x0001)    /* Get IP address */
#define SIOCGIFDSTADDR _SIOC(0x0003) /* Get P-to-P address */
#define SIOCGIFBRDADDR _SIOC(0x0005) /* Get broadcast IP address */
#define SIOCGIFNETMASK _SIOC(0x0007) /* Get network mask */
#define SIOCGIFHWADDR _SIOC(0x0014)  /* Get hardware address */

#define SIOCGIFCONF _SIOC(0x0018)    /* Return an interface list (IPv4) */
#define SIOCGIFFLAGS _SIOC(0x001b)   /* Gets the interface flags */
#define SIOCGIFNAME _SIOC(0x002A)    /* Get interface name string */

/**
 * Meadow/ESPCP: NuttX emits this per-socket ioctl to push a socket's O_NONBLOCK state down
 * to the matching lwip socket here (NuttX has no FIONBIO).
 */
#define SIOCSESPNONBLOCK _SIOC(0x00F0)

/**
 *  @brief WiFi class
 *
 *  Encapsulate the properties and methods required to provide the
 *  ability to communicate with the WiFi network.
 */
class WiFiRequestHandler : public RequestHandlerBase
{
    //
    //  AddAddrInfoHandle and TakeAddrInfoHandle are private; the tests drive them directly
    //  from several tasks at once to check the handle table's locking (issue #168).
    //
    friend class TestAddrInfoHandles;

    //
    //  The event structures are private; the tests write and read them from tasks on both
    //  cores to check that readers never see a record torn between two events (issue #287).
    //
    friend class TestWiFiEventState;

    //
    //  Requests with no payload, and the access point count limit, are checked directly
    //  (issue #389).
    //
    friend class TestWiFiRequestValidation;

    /**
     * @brief Test access to the access point protocol flags (issue #249).
     */
    friend class TestAccessPointProtocols;

    /**
     * @brief Test access to the poll request protocol between a worker and a teardown (issues #239 and #395).
     */
    friend class TestPollTeardown;

    /**
     * @brief Test access to the soft-AP password checks (issue #537).
     */
    friend class TestAccessPointPassword;

private:
    /**
     *  @brief Hold the information about the originating poll request and the pollfd's.
     */
    struct poll_request_s
    {
        struct pollfd *fd;   /* Pointer to the pollfd structure of the original request. */
        uint32_t request_id; /* ID of the message sent to the ESP32. */
    };
    using poll_request_t = struct poll_request_s;

    /*
     *  Event group bits.
     */

    /**
     *  @brief Indicate if the WiFi interface can accept a new request.
     *
     *  The WIFI_READY_FOR_NEXT_COMMAND_BIT indicates if this current request has completed successfully.  It
     *  is used to block the Task from making a second request when one is already
     *  running.
     *
     *  This flag is necessary as some tasks are actually multi-stage processes.  For
     *  instance, Connecting to a network requires a start request which will generate
     *  two events, network start and got IP.  The request only ends when the IP address
     *  has been granted.
     */
    static constexpr EventBits_t WIFI_READY_FOR_NEXT_COMMAND_BIT = BIT0;

    /**
     *  @brief Indicate if the system is in the process of connecting to an access point.
     */
    static constexpr EventBits_t WIFI_CONNECTING_BIT = BIT1;

    /**
     *  @brief When set, this bit indicates that we have an active WiFi connection.
     */
    static constexpr EventBits_t WIFI_CONNECTED_BIT = BIT2;

    /**
     *  @brief When set, this indicates that the system been granted an IP address from the access point.
     */
    static constexpr EventBits_t WIFI_HAVE_IP_BIT = BIT3;

    /**
     *  @brief Indicate if an explicit disconnect has been requested.
     */
    static constexpr EventBits_t WIFI_DISCONNECT_REQUESTED_BIT = BIT4;

    /**
     *  @brief Indicate if the WiFi system has been initialised OK.
     */
    static constexpr EventBits_t WIFI_INTERFACE_STARTING_BIT = BIT5;

    /**
     *  @brief Indicate if the WiFi system has been initialised OK.
     */
    static constexpr EventBits_t WIFI_INTERFACE_STARTED_BIT = BIT6;

    /**
     *  @brief Indicate if the a request to stop the WiFi interface has been made.
     */
    static constexpr EventBits_t WIFI_INTERFACE_STOP_REQUESTED_BIT = BIT7;

    /**
     *  @brief Indicate if the scan for access points has completed.
     */
    static constexpr EventBits_t WIFI_SCAN_COMPLETE_BIT = BIT8;

    /**
     *  @brief Indicate a reset of the WiFi interface has been requested.
     */
    static constexpr EventBits_t WIFI_RESET_BIT = BIT9;

    /**
     * @brief Indicated if an access point is running on this device.
     */
    static constexpr EventBits_t WIFI_ACCESS_POINT_STARTED_BIT = BIT10;

    /**
     * @brief USed to indicate that the access point is starting.
     */
    static constexpr EventBits_t WIFI_STARTING_ACCESS_POINT_BIT = BIT11;

    /**
     *  @brief Indicate that some sort of error has occurred.
     *
     *  This will usually be problems with connections, getting the system started etc.
     */
    static constexpr EventBits_t WIFI_ERROR_BIT = BIT23;

    /**
     * @brief All of the bits that could be set in an event group.
     */
    static constexpr EventBits_t WIFI_ALL_BITS = 0x00ffffffU;

    /**
     *  @brief Stack size for the WiFi task.
     */
    static constexpr uint32_t TASK_STACK_SIZE = 8192;

    /**
     *  @brief Default scan method for WiFi networks.
     */
    const wifi_scan_method_t DEFAULT_SCAN_METHOD = WIFI_FAST_SCAN;

    /**
     *  @brief Default sort method for the WiFi networks when scanned.
     */
    const wifi_sort_method_t DEFAULT_SORT_METHOD = WIFI_CONNECT_AP_BY_SIGNAL;

    /**
     *  @brief Default RSSI when scanning for networks.
     */
    const int DEFAULT_RSSI = -127;

    /**
     *  @brief Default authorisation mode.
     */
    const wifi_auth_mode_t DEFAULT_AUTH_MODE = WIFI_AUTH_OPEN;

    /**
     *  @brief Maximum length of the string containing the SSID name.
     */
    const int MAXIMUM_SSID_LENGTH = 32;

    /**
     *  @brief Maximum length of the password for the access point.
     */
    const int MAXIMUM_PASSWORD_LENGTH = 64;

    /**
     *  @brief Shortest passphrase the soft-AP accepts: WPA2 passphrases are 8 to 63 characters (issue #537).
     */
    static constexpr size_t MINIMUM_ACCESS_POINT_PASSPHRASE_LENGTH = 8;

    /**
     *  @brief Longest passphrase the soft-AP accepts.
     *
     *  A 64 character value is not accepted: whether the soft-AP would take it as a hexadecimal
     *  key has not been established on hardware (issue #537).
     */
    static constexpr size_t MAXIMUM_ACCESS_POINT_PASSPHRASE_LENGTH = 63;

    /**
     *  @brief Highest channel number a soft-AP can be asked for; 0 leaves the channel to the ESP32 (issue #294).
     *
     *  Which of the channels the radio may use depends on the country, and the WiFi driver refuses the others.
     */
    static constexpr uint8_t MAXIMUM_ACCESS_POINT_CHANNEL = 14;

    /**
     *  @brief GPIO Pin connected to the antenna selection switch
     *  which will connect the on board antenna to the ESP32.
     */
    static const gpio_num_t ON_BOARD_ANTENNA_PIN;

    /**
     *  @brief GPIO Pin connected to the antenna selection switch
     *  which will connect the external antenna to the ESP32.
     */
    static const gpio_num_t EXTERNAL_ANTENNA_PIN;

    /**
     *  @brief Index of the wake socket file descriptor in poll request.
     */
    static const int POLL_DUMMY_FD_INDEX;

    /**
     *  @brief Index of the actual socket file descriptor in poll request.
     */
    static const int POLL_FD_INDEX;

    /**
     *  @brief Pointer to the single instance of the WiFiRequestHandler.
     */
    static WiFiRequestHandler *_instance;

    /**
     *  @brief Event group containing 24-bits used to indicate the state of the WiFi connection.
     */
    static EventGroupHandle_t _xWiFiEventGroup;

    /**
     *  @brief Configuration of the WiFi network.
     */
    wifi_config_t *_wifiConfig = nullptr;

    /**
     *  @brief Current retry count.
     *
     *  Reset on the WiFi task when a connection or scan starts, and reset, read and
     *  incremented on the event loop as the station disconnects and reconnects, so it is
     *  atomic (issue #168).
     */
    std::atomic<uint32_t> _currentRetryCount {0};

    /**
     *  @brief Information about the access point that we have connected to.
     *
     *  This will be filled with 0 at startup and when the device disconnects from an access point.
     */
    wifi_event_sta_connected_t _apInformation {};

    /**
     *  @brief Information about the disconnect reason.
     *
     *  This will be filled with 0 at startup and should only be populated following a disconnect event.
     */
    wifi_event_sta_disconnected_t _disconnectData {};

    /**
     *  @brief Current IP information (IP address, subnet mask and gateway).
     *
     *  This will be filled with 0 at startup and when the device disconnects from an access point.
     */
    esp_netif_ip_info_t _ipInformation {};

    /**
     *  @brief Mutex guarding _apInformation, _disconnectData and _ipInformation.
     *
     *  The structures are written by the WiFi and IP event handlers on the ESP-IDF event
     *  loop and read on the WiFi task to build responses, so a reader could see, for
     *  example, an ssid and an ssid_len from two different events (issue #287).  Every
     *  access copies in or out under this mutex and uses the copy.
     */
    static SemaphoreHandle_t EventStateMutex();

    /**
     *  @brief Get a copy of the data from the most recent disconnection.
     */
    [[nodiscard]] wifi_event_sta_disconnected_t GetDisconnectData() const;

    /**
     *  @brief Network Interface Handle for the board when running in station mode
     *  i.e. as a device connected to an access point.
     *
     *  Created and destroyed on the WiFi task, cleared on the event loop when the station stops, and read by the POSIX handlers on the thread pool, so it is atomic (issue #168).
     */
    static std::atomic<esp_netif_t *> _stationNetIfHandle;

    /**
     *  @brief Network Interface Handle for the board when it is acting as a soft
     *  access point.
     */
    static esp_netif_t *_softApNetIfHandle;

    /**
     *  @brief Name of the NVS storage holding the _currentAntenna value.
     */
    static const char *ANTENNA_TYPE_NAME;

    /**
     *  @brief Should the system automatically reconnect to an access point should there
     *  be a problem and the current connection is dropped.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<bool> _automaticReconnect;

    /**
     *  @brief Name of the NVS storage holding the _automaticReconnect value.
     */
    static const char *AUTOMATIC_RECONNECT_NAME;

    /**
     *  @brief Indicate if the network should start automatically on reboot.
     */
    static bool _automaticallyStartNetwork;

    /**
     *  @brief Name of the NVS storage holding the _automaticallyStartNetwork value.
     */
    static const char *AUTOMATICALLY_START_NETWORK_NAME;

    /**
     *  Maximum number of times a failed event should retry before raising an error.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<uint32_t> _maximumRetryCount;

    /**
     *  @brief Name of the NVS storage holding the _maximumRetryCount value.
     */
    static const char *MAXIMUM_RETRY_COUNT_NAME;

    /**
     *  @brief Value used for the maximum retry count when NVS holds nothing for it.
     */
    static constexpr uint32_t DEFAULT_MAXIMUM_RETRY_COUNT = 10;

    /**
     *  @brief Indicate if the system should connect to a time server and get the
     *  current time at startup.
     */
    static bool _getTimeAtStartup;

    /**
     *  @brief Name fo the storage in NVS that holds the value indicating that the
     *  system should get the time at startup.
     */
    static const char *GET_TIME_AT_STARTUP_NAME;

    /**
     *  @brief Indicate if we should use DHCP.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<bool> _useDhcp;

    /**
     *  @brief Name of the storage holding the _useDhcp configuration setting.
     */
    static const char *USE_DHCP_NAME;

    /**
     *  @brief Default access [oint to be used when automatically connecting.
     */
    static char *_defaultAccessPoint;

    /**
     *  @brief Password for the access point.
     */
    static char *_password;

    /**
     *  @brief Mutex guarding _defaultAccessPoint and _password.
     *
     *  The System task sets them from a configuration request while the WiFi task reads
     *  them to connect, and each handler has its own task, so nothing else keeps the two
     *  apart.  Created on first use so the setters and getters are safe whenever they run.
     */
    static SemaphoreHandle_t CredentialsMutex();

    /**
     *  @brief List of valid country codes.
     */
    static const char * const _validCountryCodes[];

    /**
     * @brief Country code for the WiFi configuration.
     *
     *  Always points at an entry of _validCountryCodes, never at a copy on the heap, so it
     *  is never released.  It is set on the System task and read on the WiFi task, so it is
     *  atomic, and a reader always sees one valid code or another (issue #168).
     */
    static std::atomic<const char *> _countryCode;

    /**
     * @brief Name of the storage in NVS holding the country code.
     */
    static const char *COUNTRY_CODE_NAME;

    /**
     *  @brief Name of the NTP server to be used when using NTP to set the time
     *  when the board starts.
     */
    static const char *_ntpServer;

    /**
     *  @brief Name of the storage space in NVS holding the timezone information.
     */
    static const char *TIMEZONE_NAME;

    /**
     *  @brief Timezone to be used when the ESP32 starts.  Default will be UTC.
     */
    static const char *_timezone;

    /**
     *  @brief Name of the storage space in NVS holding the NTP server information.
     */
    static const char *NTP_SERVER_NAME;

    /**
     *  @brief Static IP address when not using DHCP.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<uint32_t> _staticIpAddress;

    /**
     *  @brief Name of the storage space holding the static IP address.
     */
    static const char *STATIC_IP_ADDRESS_NAME;

    /**
     *  @brief Static subnet mask when not using DHCP.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<uint32_t> _staticSubNetMask;

    /**
     * @brief Name of the storage holding the static subnet mask.
     */
    static const char *STATIC_SUBNET_MASK_NAME;

    /**
     *  @brief DNS server when not using DHCP.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<uint32_t> _dnsServer;

    /**
     *  @brief Name of the storage in NVS holding the DNS server IP address.
     */
    static const char *DNS_SERVER_NAME;

    /**
     *  @brief IP address of the default gateway when not using DHCP.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<uint32_t> _defaultGateway;

    /**
     *  @brief Name of the storage space holding the IP address of the default gateway.
     */
    static const char *DEFAULT_GATEWAY_NAME;

    /**
     *  @brief Board (station) MAC address requested through SetMacAddress, applied the
     *      next time the station interface starts.  Only meaningful when
     *      _stationMacAddressOverrideIsSet is true.
     */
    static uint8_t _stationMacAddressOverride[6];

    /**
     *  @brief True when SetMacAddress has been given a board MAC address to apply.
     */
    static bool _stationMacAddressOverrideIsSet;

    /**
     *  @brief Mutex guarding _stationMacAddressOverride and _stationMacAddressOverrideIsSet.
     *
     *  SetMacAddress runs on the System task and StartWiFiInterface applies the address on
     *  the WiFi task, and six bytes and a flag cannot be updated atomically (issue #168).
     */
    static SemaphoreHandle_t StationMacAddressOverrideMutex();

    /**
     *  @brief Software access point MAC address requested through SetMacAddress, applied
     *      the next time the access point interface starts.  Only meaningful when
     *      _softApMacAddressOverrideIsSet is true.
     */
    static uint8_t _softApMacAddressOverride[6];

    /**
     *  @brief True when SetMacAddress has been given a software access point MAC address
     *      to apply.
     */
    static bool _softApMacAddressOverrideIsSet;

    /**
     *  @brief Default value for the WiFi timeout.
     *
     *  Set on the System task and read on the WiFi task and the event loop, so it is atomic (issue #168).
     */
    static std::atomic<uint32_t> _wifiTimeout;

    /**
     *  @brief Name of the storage space holding the default WiFi timeout.
     */
    static const char *DEFAULT_WIFI_TIMEOUT_NAME;

    /**
     *  @brief A poll request that is active, and the state its worker and its teardown share.
     *
     *  The worker that runs PollSocket owns the request while it is blocked in poll().  The flags
     *  are read and written only with the poll request list locked.  A teardown claims the request by
     *  removing it from the list and setting Cancelled, wakes the poll, and waits for the worker to
     *  say Finished; whichever of the two comes last releases it (issue #395).
     */
    struct ActivePoll
    {
        /**
         *  @brief The polled socket, at POLL_FD_INDEX, and the wake socket, at POLL_DUMMY_FD_INDEX.
         */
        struct pollfd Descriptors[2];

        /**
         *  @brief Message ID of the setup request, the key of the request in the list.
         */
        uint32_t RequestId;

        /**
         *  @brief Given by the worker when it has finished with a request that was torn down.
         */
        SemaphoreHandle_t Finished;

        /**
         *  @brief Set by the teardown that claimed the request.
         */
        bool Cancelled;

        /**
         *  @brief Set by the worker, for a torn down request, once it no longer uses the request.
         */
        bool WorkerDone;

        /**
         *  @brief Set by a teardown that stopped waiting, leaving the worker to free the request.
         */
        bool Abandoned;

        /**
         *  @brief How long the worker polls, in milliseconds, or -1 to poll until the socket has an event.
         *
         *  Taken from the setup request.  When it runs out, the poll ends with no events and the worker reports
         *  that to the STM32, which frees the worker of a poll whose teardown was lost.
         */
        int32_t TimeoutMs;
    };

    /**
     *  @brief List of active poll requests.
     */
    static std::map<uint32_t, ActivePoll *> _pollRequests;

    /**
     *  @brief Milliseconds a teardown waits for the poll to stop.
     *
     *  Not constant so that a test can shorten it.
     */
    static uint32_t _pollCancelTimeout;

    /**
     *  @brief Mutex for the poll request linked list.
     */
    static SemaphoreHandle_t _pollRequestListMutex;

    /**
     *  @brief Socket handles the STM32 has been given, mapped to the lwIP descriptors behind them.
     *
     *  Every handler that takes a socket handle from the STM32 looks it up here first, so a
     *  handle this handler never issued cannot reach another descriptor, such as an open
     *  LittleFS file or a poll request's dummy socket.  Today each handle is the descriptor
     *  itself.  Keying the map by the STM32's handle means handles the STM32 creates can be
     *  mapped to lwIP descriptors later without changing the handlers.
     */
    static std::map<int32_t, int> _socketHandles;

    /**
     *  @brief Mutex for _socketHandles, which handlers on several pool threads use at once.
     */
    static SemaphoreHandle_t _socketHandlesMutex;

    /**
     * @brief Mutex for the list of connected nodes.
     */
    SemaphoreHandle_t _connectedNodesListMutex;

    /**
     * @brief List of the nodes connected to this device in configured as an access point.
     *
     *  A node is added when it associates, with the IP address 0, and the lease completes the
     *  record with the address it was given (issue #332).  So the list holds every associated
     *  node, and only those with an address have been reported to the STM32.
     */
    std::map<uint64_t, uint32_t> _connectedNodes;

    /**
     * @brief Progressive delay object to all of back off for some operations.
     */
    ProgressiveDelay *_progressiveDelay;

    /**
     *  @brief Empty string for use when we need to pass a string but do not have one.
     */
    static char _emptyString[1];

    /*
     *  Private methods.
     */

    /**
     * @brief Get the _instance object
     *
     * @return WiFiRequestHandler*
     */
    static WiFiRequestHandler *GetInstance();

    /**
     *  @brief This method will dispatch incoming messages to the appropriate request handler.
     */
    void DispatchRequest(Message *request) override;

    /**
     *  @brief Answer a request that the thread pool could not take.
     *
     *  @param request
     *      Request that was refused.  It becomes the response and is queued for the STM32.
     */
    static void RespondThreadPoolIsFull(Message *request);

    /**
     *  @brief Instance helper method for the static EventHandler method.
     */
    void EventHandlerHelper(esp_event_base_t eventBase, int32_t eventId, void *eventData);

    /**
     *  @brief Lock the _pollRequests object.
     */
    static inline void LockPollRequests();

    /**
     *  @brief Unlock the _pollRequests object.
     */
    static inline void UnlockPollRequests();

    /**
     *  @brief Clear the _ipInformation and _disconnectData structures.
     */
    static void ClearIpAndDisconnectData();

    /**
     *  Process the request from the managed code to change the antenna.
     */
    static void SetAntennaRequest(Message *message);

    /**
     *  @brief Copy the IP and access point structure into the connection event data structure.
     */
    void PopulateConnectionEventDataStructure(Esp32Messaging::ConnectEventData *ed) const;

    /**
     *  @brief Raise the ConnectToAccessPointEvent for the managed code.
     */
    void RaiseConnectToAccessPointEvent(StatusCodes::StatusCodes status);

    /**
     *  @brief Raise the RaiseDisconnectEvent for the managed code.
     */
    void RaiseDisconnectEvent();

    /**
     * @brief Raise the NetworkConnectingEvent for the managed code.
     */
    void RaiseNetworkConnectingEvent();

    /**
     * @brief Raise the NetworkRetryCountExceededEvent for the managed code.
     */
    void RaiseNetworkRetryCountExceededEvent();

    /**
     *  @brief Raise the ErrorEvent for the managed code.
     *
     *  @param statusCode
     *      Status code to be reported with the event.
     *
     *  @param payload
     *      Heap-allocated payload for the event, or nullptr.  Ownership passes to this
     *      method: it is either handed to the outgoing message or released here, on every
     *      path, before the method returns.
     *
     *  @param payloadLength
     *      Number of bytes in payload.
     */
    static void RaiseErrorEvent(StatusCodes::StatusCodes statusCode, uint8_t *payload, uint32_t payloadLength);

    /**
     *  @brief Start the network interface ready for the device to be configured
     *  as either an access point (softAP) or as a network device (station).
     */
    esp_err_t StartWiFiInterface(wifi_mode_t mode, const Esp32Messaging::AccessPointInformation *accessPointInformation);

    /**
     *  @brief Stop the WiFi Adapter.
     *
     *  This request could come from an explicit stop request of from a disconnect request.
     */
    StatusCodes::StatusCodes StopWiFIAdapter();

    /**
     *  @brief Disconnect from any access points.
     */
    static StatusCodes::StatusCodes DisconnectFromAccessPoint();

    /**
     *  @brief Disconnect from the current access point.
     */
    void DisconnectFromAccessPoint(Message *message);

    /**
     *  @brief Connect to the specified access point starting the network interface if necessary.
     */
    StatusCodes::StatusCodes ConnectToAccessPoint(const Esp32Messaging::AccessPointInformation *accessPointInformation);

#if CONFIG_ETH_USE_OPENETH
    /**
     *  @brief Bring up QEMU's emulated Ethernet in place of joining an access point.
     */
    StatusCodes::StatusCodes ConnectToEmulatedEthernet();

    /**
     *  @brief Handle the emulated Ethernet interface being given an address.
     */
    static void EmulatedEthernetGotIp(void *arg, esp_event_base_t eventBase, int32_t eventId, void *eventData);
#endif

    /**
     *  @brief Connect to an access point.
     */
    void ConnectToAccessPoint(Message *message);

    /**
     *  @brief Connect to the default access point.
     */
    void ConnectToDefaultAccessPoint(Message *message);

    /**
     *  @brief Start the access point.
     */
    void StartAccessPoint(Message *message);

    /**
     *  @brief Stop the access point if it is running.
     */
    static void StopAccessPoint(Message *message);

    /**
     * @brief Extract and validate the access point information.
     *
     * @param status Set to the reason when nullptr is returned.
     *
     * @return Esp32Messaging::AccessPointInformation*
     */
    Esp32Messaging::AccessPointInformation *ExtractAndValidateAccessPointInformation(const uint8_t *data, uint32_t dataLength, StatusCodes::StatusCodes &status) const;

    /**
     * @brief Is this a passphrase the soft-AP can be started with, for a mode that has one?
     *
     *  A passphrase is 8 to 63 characters.  64 characters is refused until it is established on
     *  hardware that the soft-AP takes them as a hexadecimal key (issue #537).
     *
     * @param password Password to check.
     *
     * @return true if the soft-AP can be started with the password.
     */
    static bool IsValidAccessPointPassword(const char *password);

    /**
     * @brief Work out the authentication mode the soft-AP is started with (issue #294).
     *
     *  No password means an open soft-AP, whatever mode was asked for.  With a password the mode
     *  asked for is used: WPA, WPA2, WPA/WPA2, WPA3 or WPA2/WPA3 with a passphrase of 8 to 63
     *  characters.  Open with a password is refused rather than quietly leaving the soft-AP
     *  unprotected, WEP and WPA2 Enterprise are not supported by a soft-AP, and a mode that is
     *  not one of WiFiAuthenticationMode is invalid.
     *
     * @param password Password asked for; nullptr, which is what an empty one is decoded as, and "" are no password.
     * @param requestedMode WiFiAuthenticationMode asked for.
     * @param authenticationMode Set to the mode the soft-AP is started with when the result is CompletedOk.
     *
     * @return CompletedOk, InvalidWiFiCredentials for a password the mode cannot use, NotImplemented
     *  for a mode a soft-AP does not support, InvalidRequest for a mode that does not exist.
     */
    static StatusCodes::StatusCodes ResolveAccessPointAuthentication(const char *password, uint8_t requestedMode, wifi_auth_mode_t &authenticationMode);

    /**
     * @brief Build the soft-AP configuration from the access point information asked for (issue #294).
     *
     *  The information must have been through ExtractAndValidateAccessPointInformation.
     *
     * @param information Validated access point information.
     * @param config Set to the soft-AP configuration.
     */
    static void BuildAccessPointConfiguration(const Esp32Messaging::AccessPointInformation *information, wifi_config_t &config);

    /**
     * @brief Raise a node connect / disconnect event for the C# code.
     */
    static void RaiseNodeConnectionChangeEvent(WiFiFunction::WiFiFunction eventType, const Esp32Messaging::NodeConnectionChangeEventData *data);

    /**
     *  @brief Get a list of available access points.
     */
    void ScanForAccessPoints(Message *message);

    /**
     *  @brief Clear the default access point and password from NVS.
     */
    static void ClearDefaultAccessPointAndPassword(Message *message);

    /**
     *  @brief Indicate whether the given country code is one of _validCountryCodes.
     *
     *  @param code
     *      Country code to check, which may be nullptr.
     *
     *  @returns
     *      true if code is non-null and matches one of _validCountryCodes.
     */
    static bool IsValidCountryCode(const char *code);

    /**
     *  @brief Find the entry of _validCountryCodes matching the given country code.
     *
     *  @param code
     *      Country code to look up, which may be nullptr.
     *
     *  @returns
     *      The matching entry of _validCountryCodes, which is never released, or nullptr if
     *      code is not one of them.
     */
    static const char *FindCountryCode(const char *code);

    /**
     *  @brief Convert the Antenna enum representation of an antenna into a GPIO pin.
     */
    static gpio_num_t ConvertAntennaToPin(AntennaTypes::AntennaTypes antenna);

    /**
     *  @brief Combine the protocol flags of a scanned access point into one WiFiAccessPointProtocols value.
     *
     *  Each flag of the record is a one bit field, so they cannot just be ORed together: the result
     *  would only ever be 0 or 1 (issue #249).  Each is given its own bit of the shared enum.
     *
     *  @param record Access point record from a scan.
     *
     *  @return The protocols as a combination of WiFiAccessPointProtocols values.
     */
    static uint32_t ConvertProtocols(const wifi_ap_record_t &record);

    /**
     *  @brief Largest number of access points a scan reports.
     *
     *  A list is an 8 byte header and then 47 bytes for each access point
     *  (Encoders::EncodedAccessPointBufferSize), and has to fit in one message.
     */
    static constexpr uint16_t MAXIMUM_ACCESS_POINTS = 174;

    /**
     *  @brief Limit the number of access points reported to the number that fit in one message.
     *
     *  @param found Number of access points the scan found.
     *
     *  @return The number to report, no more than MAXIMUM_ACCESS_POINTS.
     */
    static uint16_t LimitAccessPointCount(uint16_t found);

    /**
     *  @brief Change the current antenna and activate it.
     */
    static void SwitchAntenna(AntennaTypes::AntennaTypes newAntenna);

    /**
     *  @brief Private constructor for the class.
     */
    WiFiRequestHandler();

    /**
     *  @brief Process the station started event (WIFI_EVENT_STA_START).
     */
    static void StationStartedEvent();

    /**
     *  @brief Process the station stopped event (WIFI_EVENT_STA_STOP).
     */
    static void StationStoppedEvent();

    /**
     *  @brief Process the access point stopped event (WIFI_EVENT_AP_START).
     */
    static void AccessPointStartedEvent();

    /**
     *  @brief Process the access point stopped event (WIFI_EVENT_AP_STOP).
     */
    void AccessPointStoppedEvent();

    /**
     *  @brief Process the WiFi connecting and getting an IP address event
     */
    void StationGotIpEvent(const ip_event_got_ip_t *eventData);

    /**
     *  @brief Process the station losing its IP address event (IP_EVENT_STA_LOST_IP).
     */
    void StationLostIpEvent();

    /**
     *  @brief Process the station connected to access point event (WIFI_EVENT_STA_CONNECTED).
     */
    void StationConnectedEvent(const wifi_event_sta_connected_t *eventData);

    /**
     *  @brief Destroy the station and soft access point network interfaces, if there are any.
     */
    static void DestroyNetworkInterfaces();

    /**
     *  @brief Processes the station disconnected event (WIFI_EVENT_STA_DISCONNECTED).
     */
    void StationDisconnectedEvent(const wifi_event_sta_disconnected_t *eventData);

    /**
     * @brief Process a node associating with the access point.
     *
     *  The node is added to the connected nodes with no IP address.  It is reported to the
     *  STM32 when it is given one (issue #332).
     *
     * @param eventData
     *      Information about the node that has associated, including its MAC address.
     */
    void NodeAssociatedEvent(const wifi_event_ap_staconnected_t *eventData);

    /**
     * @brief Process the node connecting to access point event.
     *
     * @param eventData
     *      Information about the node that has connected to the access point,
     *      including its MAC address and the DHCP-assigned IP address.
     */
    void NodeConnectedEvent(const ip_event_assigned_ip_to_client_t *eventData);

    /**
     * @brief Processes the node disconnecting from the access point event.
     */
    void NodeDisconnectedEvent(const wifi_event_ap_stadisconnected_t *eventData);

    /**
     * @brief Processes when the IP address is obtained from the access point event.
     */
    static void RaiseNetworkGotIpEvent();

    /**
     * @brief Raise the NetworkLostIpEvent for the managed code.
     */
    static void RaiseNetworkLostIpEvent();

    /**
     * @brief Lock the _connectedNodes object.
     */
    void LockConnectedNodesMap();

    /**
     * @brief Unlock the _connectedNodes object.
     */
    void UnlockConnectedNodesMap();

    /**
     * @brief Extract an encoded integer setsockopt option value.
     */
    static uint8_t *ExtractIntegerSocketOptionValue(const uint8_t *data, uint32_t dataLength, socklen_t *length);

    /**
     * @brief Setup the socket value and length for calls to SetSockOpt.
     *
     *  On nullptr, errorNumber holds the errno to report; it is left alone otherwise.
     */
    static uint8_t *GetSocketOptionValue(int name, const uint8_t *optionValue, uint32_t optionValueLength, socklen_t *length, int *errorNumber);

    /**
     * @brief Setup the TCP value and length for calls to SetSockOpt.
     */
    static uint8_t *GetTcpOptionValue(int name, const uint8_t *optionValue, uint32_t optionValueLength, socklen_t *length);

    //----------------------------------------------------------------------
    //
    //                      POSIX Calls start here.

    /**
     * @brief Map from a handle handed to the STM32 to the addrinfo chain getaddrinfo()
     *  allocated for it.
     *
     *  GetAddrInfo hands the STM32 a handle instead of the chain's real heap address, and
     *  FreeAddrInfo looks the handle up here rather than trusting whatever value comes
     *  back on the wire.  A handle is removed as soon as it is looked up, so a stale or
     *  replayed handle - including one a still-connected STM32 held across an ESP32
     *  restart - is refused rather than freeing memory it no longer owns or freeing it
     *  twice.
     */
    static std::map<uint32_t, struct addrinfo *> _addrInfoHandles;

    /**
     * @brief Next handle AddAddrInfoHandle will hand out.
     *
     *  0 is never assigned, so it doubles as an unambiguous "no handle" value.
     */
    static uint32_t _nextAddrInfoHandle;

    /**
     *  @brief Mutex for _addrInfoHandles and _nextAddrInfoHandle.
     */
    static SemaphoreHandle_t AddrInfoHandlesMutex();

    /**
     * @brief Record addressInformation under a new handle for a later FreeAddrInfo call
     *  to find.
     *
     * @param addressInformation
     *      Chain of addrinfo structures returned by getaddrinfo().  Ownership is not
     *      taken; the caller remains responsible for it until TakeAddrInfoHandle returns
     *      it back.
     *
     * @returns
     *      Handle to send to the STM32 in place of addressInformation's real address.
     */
    static uint32_t AddAddrInfoHandle(struct addrinfo *addressInformation);

    /**
     * @brief Look up and remove the addrinfo chain recorded under handle.
     *
     * @param handle
     *      Handle the STM32 is asking to free.
     *
     * @returns
     *      The addrinfo chain, or nullptr if handle is not currently held, either because
     *      it was never issued or because it has already been taken.
     */
    static struct addrinfo *TakeAddrInfoHandle(uint32_t handle);

    /**
     *  @brief Provide a mechanism for the STM32 to call the getaddrinfo method.
     */
    static StatusCodes::StatusCodes GetAddrInfo(Esp32Messaging::GetAddrInfoRequest *request, Esp32Messaging::GetAddrInfoResponse *response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the getaddrinfo method.
     */
    static void GetAddrInfo(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the socket method.
     */
    static void Socket(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the connect method.
     */
    static void Connect(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the freeaddrinfo method.
     */
    static void FreeAddrInfo(void *vpMessage);

    /**
     * @brief Process the setsockopt request from the STM32.
     *
     * @param request Request from the STM32.
     * @param response Response to the STM32.
     *
     * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
     *         StatusCodes::Failure if there is an invalid parameter or mapping error,
     *         StatusCodes::EspOutOfMemory if memory allocation fails.
     */
    static StatusCodes::StatusCodes SetSockOpt(const Esp32Messaging::SetSockOptRequest *request, Esp32Messaging::IntegerAndErrnoResponse &response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the setsockopt method.
     */
    static void SetSockOpt(void *vpMessage);

    /**
     * @brief Process the SO_SNDTIMEO and SO_SNDTIMEO get socket option.
     */
    static StatusCodes::StatusCodes GetSendReceiveOption(int socket, int level, int optionName, Esp32Messaging::GetSockOptResponse &response);

    /**
     * @brief Process the SO_LINGER get socket option.
     */
    static StatusCodes::StatusCodes GetLingerOption(int socket, int level, int optionName, Esp32Messaging::GetSockOptResponse &response);

    /**
     * @brief Process a get socket option with an integer value (SO_RCVBUF and TCP_NODELAY).
     */
    static StatusCodes::StatusCodes GetIntegerOption(int socket, int level, int optionName, Esp32Messaging::GetSockOptResponse &response);

    /**
     * @brief Process the SO_ERROR get socket option (pending socket error).
     *
     * Needed for non-blocking connect: after the socket polls writable the F7/.NET
     * reads SO_ERROR to get the final connect result (0 = success). The value is an
     * errno, so it is translated ESP->NuttX before being returned.
     */
    static StatusCodes::StatusCodes GetErrorOption(int socket, int level, int optionName, Esp32Messaging::GetSockOptResponse &response);

    /**
     * @brief Read a SOL_SOCKET option for GetSockOpt.
     */
    static StatusCodes::StatusCodes GetSocketLevelOption(int descriptor, int optionName, Esp32Messaging::GetSockOptResponse &response);

    /**
     * @brief Process the getsockopt request from the STM32.
     */
    static StatusCodes::StatusCodes GetSockOpt(const Esp32Messaging::GetSockOptRequest *request, Esp32Messaging::GetSockOptResponse &response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the getsockopt method.
     */
    static void GetSockOpt(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the close method.
     */

    static void Close(void *vpMessage);

    /**
     * @brief Provide a mechanism for the STM32 to call the sendto method.
     *
     * @param request Request from the STM32.
     * @param response Response to the STM32.
     *
     * @return StatusCodes::CompletedOk if the sendto operation succeeds,
     *         StatusCodes::EspOutOfMemory if memory allocation fails.
     */
    static StatusCodes::StatusCodes SendTo(const Esp32Messaging::SendToRequest *request, Esp32Messaging::IntegerAndErrnoResponse &response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the sendto method.
     */
    static void SendTo(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the send method.
     */
    static void Send(void *vpMessage);

    /**
     * @brief Process the recvfrom request from the STM32.
     *
     * @param request Request from the STM32.
     * @param response Response to the STM32.
     * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
     *         StatusCodes::EspOutOfMemory if memory allocation fails.
     */
    static StatusCodes::StatusCodes RecvFrom(const Esp32Messaging::RecvFromRequest *request, Esp32Messaging::RecvFromResponse &response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the sendmsg method.
     */
    static void SendMsg(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the recvmsg method.
     */
    static void RecvMsg(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the recvfrom method.
     */
    static void RecvFrom(void *vpMessage);

    /**
     *  @brief Setup a poll request an assign it to a thread in the thread pool.
     */
    static int PollSetup(void *vpMessage);

    /**
     *  @brief Teardown a poll request that has previously been setup by PollSetup.
     */
    static int PollTeardown(void *vpMessage);

    /**
     *  @brief Execute the actual request to poll a socket.
     */
    static void PollSocket(void *activePollPointer);

    /**
     *  @brief Open the socket a poll request is woken up with, connected to itself.
     */
    static int OpenWakeSocket();

    /**
     *  @brief Make a poll request with its wake socket and add it to the active requests.
     */
    static ActivePoll *CreateActivePoll(int descriptor, int32_t events, uint32_t requestId, int32_t timeoutMs = -1);

    /**
     *  @brief Close the wake socket of a poll request and free the request.
     */
    static void ReleaseActivePoll(ActivePoll *&activePoll);

    /**
     *  @brief Record a socket this handler created and return the handle the STM32 should use for it.
     */
    static int32_t RegisterSocket(int descriptor);

    /**
     *  @brief Find the lwIP descriptor behind a socket handle from the STM32.
     */
    static bool FindSocket(int32_t handle, int *descriptor);

    /**
     *  @brief Forget a socket handle once the socket behind it has been closed.
     */
    static void ReleaseSocket(int32_t handle);

    /**
     *  @brief Debug method to dump all of the active poll requests.
     */
    static void DumpActivePollRequests();

    /**
     *  @brief Provide a mechanism for the STM32 to call the poll method.
     */
    static void Poll(void *vpMessage);

    /**
     * @brief Bind a socket to an address.
     *
     * @param request Request from the STM32.
     * @param response Response to the STM32.
     * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
     *         StatusCodes::EspOutOfMemory if memory allocation fails.
     */
    static StatusCodes::StatusCodes Bind(const Esp32Messaging::BindRequest *request, Esp32Messaging::IntegerAndErrnoResponse &response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the bind method.
     */
    static void Bind(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the listen method.
     */
    static void Listen(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the shutdown method.
     */
    static void Shutdown(void *vpMessage);

    /**
     * @brief Process the accept request from the STM32.
     *
     * @param request Request from the STM32.
     * @param response Response to the STM32.
     *
     * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
     *         StatusCodes::EspOutOfMemory if memory allocation fails.
     */
    static StatusCodes::StatusCodes Accept(const Esp32Messaging::AcceptRequest *request, Esp32Messaging::AcceptResponse &response);

    /**
     *  @brief Provide a mechanism for the STM32 to call the accept method.
     */
    static void Accept(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the simulated ioctl method.
     */
    static void Ioctl(void *vpMessage);

    /**
     * @brief Provide a mechanism to call the getsockname or getpeername.
     *
     * @param request Request from the STM32.
     * @param methodToCall Indicate if we are calling getsockname or getpeername.
     * @param response Response to the STM32.
     *
     * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
     *         StatusCodes::EspOutOfMemory if memory allocation fails.
     */
    static StatusCodes::StatusCodes GetSockPeerName(const Esp32Messaging::GetSockPeerNameRequest *request, WiFiFunction::WiFiFunction methodToCall, Esp32Messaging::GetSockPeerNameResponse &response);

    /**
     *  @brief Provide a mechanism to call the getsockname or getpeername.
     */
    static void GetSockPeerName(void *vpMessage, WiFiFunction::WiFiFunction methodToCall);

    /**
     *  @brief Provide a mechanism for the STM32 to call the simulated getsockname method.
     */
    static void GetSockName(void *vpMessage);

    /**
     *  @brief Provide a mechanism for the STM32 to call the simulated getpeername method.
     */
    static void GetPeerName(void *vpMessage);

    /**
     *  @brief Method called when the time server has supplied updated time information.
     */
    static void NtpServerCallback(const struct timeval *tv);

    /**
     *  @brief Indicate if we have a valid WiFi connection.
     */
    static bool IsConnected();

public:
    /**
     *  @brief Name of the component / task for the WiFi system.
     */
    static const char *COMPONENT_NAME;

    /**
     *  @brief Name of the storage in NVS holding the default access point.
     */
    static const char *DEFAULT_ACCESS_POINT_NAME;

    /**
     *  @brief Name of the storage in NVS holding the password for the access point.
     */
    static const char *PASSWORD_NAME;

    /**
     *  @brief Constructor for the WiFi object.
     */
    explicit WiFiRequestHandler(IMessageDispatcher *messageDispatcher);

    /**
     *  @brief Private destructor for the class.
     */
    ~WiFiRequestHandler() override;

    /**
     *  @brief Perform and class level setup required before an instance can be used.
     */
    void Setup() override;

    /**
     *  @brief This is the event handler called by FreeRTOS.
     *
     *  It merely passes the event on to an internal private event handler
     *  within the class.
     */
    static void EventHandler(void *arg, esp_event_base_t eventBase, int32_t eventId, void *eventData);

    /**
     * @brief Prepare the WiFi interface for deep sleep.
     */
    static StatusCodes::StatusCodes PrepareForDeepSleep();

    /**
     *  @brief Get / Set the maximum number of retry attempts.
     */
    static uint32_t GetMaximumRetryCount();
    static StatusCodes::StatusCodes SetMaximumRetryCount(uint32_t value);

    /**
     *  @brief Get / Set the automatic reconnect property.
     */
    static bool GetAutomaticReconnect();
    static StatusCodes::StatusCodes SetAutomaticReconnect(bool value);

    /**
     *  @brief Get / Set the automatically start network property.
     */
    static bool GetAutomaticallyStartNetwork();
    static StatusCodes::StatusCodes SetAutomaticallyStartNetwork(bool value);

    /**
     *  @brief Get / Set the get time a startup configuration value.
     */
    static bool GetUseDhcp();
    static StatusCodes::StatusCodes SetUseDhcp(bool value);

    /**
     *  @brief Get / Set the name of the default access point to be used when
     *  the board starts.
     *
     *  The getter returns a copy: the System task can replace the stored value while
     *  another task is still using what it read, so a pointer to it would not stay valid.
     */
    static std::string GetDefaultAccessPoint();
    static StatusCodes::StatusCodes SetDefaultAccessPoint(const char *value);

    /**
     *  @brief Get / Set the password for the default access point.
     *
     *  The getter returns a copy, for the same reason as GetDefaultAccessPoint().
     */
    static std::string GetPassword();
    static StatusCodes::StatusCodes SetPassword(const char *value);

    /**
     *  @brief Get / Set the country code for the WiFi configuration.
     */
    static const char *GetCountryCode();
    static StatusCodes::StatusCodes SetCountryCode(const char *value = WiFiRequestHandler::_validCountryCodes[0]);

    /**
     *  @brief Get / set the default IP address when not using DHCP.
     */
    static uint32_t GetIpAddress();
    static StatusCodes::StatusCodes SetIpAddress(uint32_t value);

    /**
     *  @brief Get / set the default subnet mask when not using DHCP.
     */
    static uint32_t GetSubNetMask();
    static StatusCodes::StatusCodes SetSubNetMask(uint32_t value);

    /**
     *  @brief Get / set the IP address of the DNS server to be used when not using DHCP.
     */
    static uint32_t GetDnsServer();
    static StatusCodes::StatusCodes SetDnsServer(uint32_t value);

    /**
     *  @brief Get / set the IP address of the default gateway.
     */
    static uint32_t GetDefaultGateway();
    static StatusCodes::StatusCodes SetDefaultGateway(uint32_t value);

    /**
     *  @brief Get / Set the MAC address of the interface.
     */
    static void GetMacAddress(uint8_t *macAddress, wifi_interface_t interface);
    static StatusCodes::StatusCodes SetMacAddress(const uint8_t *macAddress, wifi_interface_t interface);

    /**
     *  @brief Get / Set the current antenna in use.
     */
    static uint8_t GetAntenna();
    static StatusCodes::StatusCodes SetAntenna(uint8_t antenna);

    /**
     *  @brief Get / Set the WiFi timeout value.
     */
    static uint32_t GetWiFiTimeout();
    static StatusCodes::StatusCodes SetWiFiTimeout(uint32_t value);
};
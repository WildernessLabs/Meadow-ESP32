/**
 * @file PosixAPIHandlers.cpp
 * @author Mark Stevens
 * @brief Implement the POSIX API handlers for the WiFi service.
 * @date 2022-12-27
 *
 * @copyright Copyright (c) 2022 Wilderness Labs
 */

#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#include "WiFiRequestHandler.hpp"
#include "Mapping.hpp"
#include "Utils.hpp"
#include "MutexLock.hpp"
#include "SystemRequestHandler.hpp"
#include "Exceptions/ThreadPoolException.hpp"

/*
 * ----------------------------------------------------------------------------
 *
 *               Initialise class level static variables.
 *
 * ----------------------------------------------------------------------------
 */

/**
 *  @brief Table mapping a handle handed to the STM32 to the addrinfo chain it stands in
 *  for.  See the declaration in WiFiRequestHandler.hpp for why this exists.
 */
std::map<uint32_t, struct addrinfo *> WiFiRequestHandler::_addrInfoHandles;

/**
 *  @brief Next handle AddAddrInfoHandle will hand out.  0 is reserved, so the first
 *  handle issued is 1.
 */
uint32_t WiFiRequestHandler::_nextAddrInfoHandle = 1;

/**
 * @brief Mutex for _addrInfoHandles and _nextAddrInfoHandle.
 *
 *  GetAddrInfo and FreeAddrInfo run on thread pool workers, and the WiFi task hands the next
 *  request to the pool without waiting for the last one, so several can change the map at
 *  once (issue #168).  A function-local static is created exactly once, on first use, even
 *  when several tasks get here together.
 *
 * @returns
 *      The mutex.
 */
SemaphoreHandle_t WiFiRequestHandler::AddrInfoHandlesMutex()
{
    static const SemaphoreHandle_t mutex = Utils::RequireCreated(xSemaphoreCreateMutex(), "the addrinfo handle table mutex");
    return (mutex);
}

/*
 * ----------------------------------------------------------------------------
 *
 *                             Methods
 *
 * ----------------------------------------------------------------------------
 */

/**
 * @brief Record addressInformation under a new handle for a later FreeAddrInfo call to
 *  find.
 *
 * @param addressInformation
 *      Chain of addrinfo structures returned by getaddrinfo().
 *
 * @returns
 *      Handle to send to the STM32 in place of addressInformation's real address.
 */
uint32_t WiFiRequestHandler::AddAddrInfoHandle(struct addrinfo * const addressInformation)
{
    MutexLock lock(AddrInfoHandlesMutex());
    const uint32_t handle = _nextAddrInfoHandle;

    _nextAddrInfoHandle++;
    if (_nextAddrInfoHandle == 0)
    {
        //
        //  Wrapped past the top of a uint32_t.  0 is never issued, so resume from 1;
        //  any handle issued this far back has certainly already been freed.
        //
        _nextAddrInfoHandle = 1;
    }

    _addrInfoHandles[handle] = addressInformation;

    return (handle);
}

/**
 * @brief Look up and remove the addrinfo chain recorded under handle.
 *
 * @param handle
 *      Handle the STM32 is asking to free.
 *
 * @returns
 *      The addrinfo chain, or nullptr if handle is not currently held.
 */
struct addrinfo *WiFiRequestHandler::TakeAddrInfoHandle(const uint32_t handle)
{
    struct addrinfo *result = nullptr;

    MutexLock lock(AddrInfoHandlesMutex());
    auto entry = _addrInfoHandles.find(handle);
    if (entry != _addrInfoHandles.end())
    {
        result = entry->second;
        _addrInfoHandles.erase(entry);
    }

    return (result);
}

/**
 * @brief Get address information.
 *
 * @param request Request from the STM32
 * @param response Response to the STM32
 * @return StatusCodes::StatusCodes Result of this method, StatusCodes::CompletedOk if the GetAddrInfo operation succeeds,
 *         StatusCodes::Failed if the GetAddrInfo operation fails.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetAddrInfo(Esp32Messaging::GetAddrInfoRequest * const request, Esp32Messaging::GetAddrInfoResponse * const response)
{
    //
    //  POSIX allows getaddrinfo with no hints, and a request without them used to crash
    //  here, as ExtractAddrInfo read the hints without checking there were any.  A request
    //  with no hints now passes NULL, which getaddrinfo treats as asking for any family,
    //  socket type and protocol.
    //
    struct addrinfo hints = {};
    const bool hasHints = (request->Hints != nullptr) && (request->HintsLength > 0);
    if (hasHints)
    {
        bool hintsMalformed = false;
        Esp32Messaging::AddrInfo *extractedHints = Encoders::ExtractAddrInfo(request->Hints, request->HintsLength, &hintsMalformed);
        Utils::DeleteAndNullifyPointer(request->Hints);

        if (extractedHints == nullptr)
        {
            return (hintsMalformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory);
        }

        hints.ai_family = extractedHints->Family;
        hints.ai_socktype = extractedHints->SocketType;

        Encoders::FreeAddrInfo(&extractedHints);
    }
    else
    {
        Utils::DeleteAndNullifyPointer(request->Hints);
    }
    //
    //  This will hold a pointer to a chain of one or more addrinfo structures.
    //
    //  It is the responsibility of the calling .NET application to ensure
    //  that FreeAddrInfo is called.  FreeAddrInfo will free the allocated
    //  memory.
    //
    struct addrinfo *addressInformation = nullptr;
    const int errorCode = getaddrinfo(request->NodeName, request->ServName, hasHints ? &hints : nullptr, &addressInformation);

    response->AddrInfoResponseErrno = Mapping::NuttxErrno(errorCode);
    if ((errorCode == 0) || (addressInformation != nullptr))
    {
        Esp32Messaging::SockAddr sa = {};
        Esp32Messaging::AddrInfo a = {};

        if (addressInformation->ai_addr != nullptr)
        {
            Mapping::GetStmValue(Mapping::AddressFamily, addressInformation->ai_addr->sa_family, reinterpret_cast<int8_t *>(&sa.Family));
            if (addressInformation->ai_addr->sa_family == AF_INET)
            {
                const auto * const sin = reinterpret_cast<const struct sockaddr_in *>(addressInformation->ai_addr);
                sa.Port = sin->sin_port;
                memcpy(&sa.Ip4Address, &sin->sin_addr, sizeof(sin->sin_addr));
            }
            //
            //  The encoded address needs a buffer of its own; a.Addr is null until it is
            //  allocated here and the encoded address is copied into the response below.
            //
            a.AddrLength = Encoders::EncodedSockAddrBufferSize(&sa);
            a.Addr = static_cast<uint8_t *>(pvPortMalloc(a.AddrLength));
            if (a.Addr == nullptr)
            {
                a.AddrLength = 0;
                response->ResLength = 0;
                freeaddrinfo(addressInformation);
                return (StatusCodes::EspOutOfMemory);
            }
            Encoders::EncodeSockAddr(&sa, a.Addr);
        }

        a.CanonName = (addressInformation->ai_canonname == nullptr) ? nullptr : strdup(addressInformation->ai_canonname);
        if ((addressInformation->ai_canonname != nullptr) && (a.CanonName == nullptr))
        {
            //
            //  Reporting success without the canonical name would tell the STM32 there is none.
            //
            Utils::DeleteAndNullifyPointer(a.Addr);
            response->ResLength = 0;
            freeaddrinfo(addressInformation);
            return (StatusCodes::EspOutOfMemory);
        }
        a.Family = addressInformation->ai_family;
        a.Flags = addressInformation->ai_flags;
        a.Next = addressInformation->ai_next;
        a.Protocol = addressInformation->ai_protocol;
        a.SocketType = addressInformation->ai_socktype;
        a.AddrLen = addressInformation->ai_addrlen;

        response->ResLength = Encoders::EncodedAddrInfoBufferSize(&a);
        response->Res = static_cast<uint8_t *>(pvPortMalloc(response->ResLength));
        if (response->Res == nullptr)
        {
            free(a.CanonName);
            Utils::DeleteAndNullifyPointer(a.Addr);
            response->ResLength = 0;
            freeaddrinfo(addressInformation);
            return (StatusCodes::EspOutOfMemory);
        }
        //
        //  A handle is only issued once addressInformation is certain to be handed to
        //  the STM32; every failure path above still frees it directly instead.  Sending
        //  the real heap address here would let a stale or corrupted value coming back
        //  from the STM32 make freeaddrinfo operate on memory it does not own.
        //
        a.MyHeapAddress = AddAddrInfoHandle(addressInformation);
        const bool encoded = Encoders::EncodeAddrInfo(&a, response->Res, response->ResLength);
        free(a.CanonName);
        Utils::DeleteAndNullifyPointer(a.Addr);
        if (!encoded)
        {
            //
            //  The handle is not going to reach the STM32, so withdraw it and release the list here.
            //
            TakeAddrInfoHandle(a.MyHeapAddress);
            freeaddrinfo(addressInformation);
            Utils::DeleteAndNullifyPointer(response->Res);
            response->ResLength = 0;
            return (StatusCodes::Failure);
        }
    }
    else
    {
        response->AddrInfoResponseErrno = Mapping::NuttxErrno(errno);
        freeaddrinfo(addressInformation);
    }
    return (StatusCodes::CompletedOk);
}

/**
 *  @brief Expose the POSIX getaddrinfo method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the getaddrinfo method.
 */
void WiFiRequestHandler::GetAddrInfo(void * const vpMessage)
{
    TRACE_MESSAGE("GetAddrInfo: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("GetAddrInfo: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("GetAddrInfo: Exit");
        return;
    }

    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;
    Esp32Messaging::GetAddrInfoResponse *response = nullptr;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("GetAddrInfo: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        response = static_cast<Esp32Messaging::GetAddrInfoResponse *>(pvPortMalloc(sizeof(Esp32Messaging::GetAddrInfoResponse)));
        if (response)
        {
            memset(response, 0, sizeof(Esp32Messaging::GetAddrInfoResponse));
            if (IsConnected())
            {
                bool malformed = false;
                Esp32Messaging::GetAddrInfoRequest *request = Encoders::ExtractGetAddrInfoRequest(message->Payload, message->PayloadLength, &malformed);
                if (request)
                {
                    result = GetAddrInfo(request, response);
                    //
                    //  We assume that GetAddrInfo call above will release request->Hints.
                    //
                    Encoders::FreeGetAddrInfoRequest(&request);
                }
                else
                {
                    result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
                }
            }
            else
            {
                response->AddrInfoResponseErrno = Mapping::NuttxErrno(ENETDOWN);
            }
        }
        else
        {
            result = StatusCodes::EspOutOfMemory;
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->PayloadLength = 0;
        message->Payload = nullptr;
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedGetAddrInfoResponseBufferSize(response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload != nullptr)
        {
            Encoders::EncodeGetAddrInfoResponse(response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
        else
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
    }
    if (response != nullptr)
    {
        Utils::DeleteAndNullifyPointer(response->Res);
        Utils::DeleteAndNullifyPointer(response);
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("GetAddrInfo: Exit");
}

/**
 *  @brief Expose the POSIX socket method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the socket method.
 */
void WiFiRequestHandler::Socket(void * const vpMessage)
{
    TRACE_MESSAGE("Socket: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Socket: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Socket: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Socket: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::SocketRequest *request = Encoders::ExtractSocketRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                TRACE_MESSAGE("Socket: Creating socket on domain %" PRIi32 ", type %" PRIi32 " and protocol %" PRIi32, request->Domain, request->Type, request->Protocol);

                if (request->Domain != AF_INET)
                {
                    //
                    //  The SockAddr wire format carries fields for an IPv6 address, but
                    //  nothing downstream of here - Bind, Connect, SendTo, SendMsg, Accept,
                    //  GetSockName/GetPeerName - decodes or reports anything but an AF_INET
                    //  address.  Refusing the domain here means those never have to cope
                    //  with an address family they cannot represent.
                    //
                    response.Result = -1;
                    response.ResponseErrno = Mapping::NuttxErrno(EAFNOSUPPORT);
                }
                else
                {
                    response.Result = socket(request->Domain, request->Type, request->Protocol);
                    if (response.Result < 0)
                    {
                        TRACE_MESSAGE("Socket: Error code: %" PRIi32 " - %s", static_cast<int32_t>(errno), strerror(errno));
                        response.ResponseErrno = Mapping::NuttxErrno(errno);
                    }
                    else
                    {
                        response.Result = RegisterSocket(response.Result);
                        TRACE_MESSAGE("Socket: Created socket %" PRIi32, response.Result);
                        response.ResponseErrno = 0;
                    }
                }
                Utils::DeleteAndNullifyPointer(request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->PayloadLength = 0;
        message->Payload = nullptr;
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload != nullptr)
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
        else
        {
            message->PayloadLength = 0;
            message->Payload = nullptr;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Socket: Exit");
}

/**
 *  @brief Expose the POSIX connect method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the connect method.
 */
void WiFiRequestHandler::Connect(void * const vpMessage)
{
    TRACE_MESSAGE("Connect: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Connect: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Connect: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Connect: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::ConnectRequest *request = Encoders::ExtractConnectRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                if (request->AddrLength == 0)
                {
                    //
                    //  request->Addr is nullptr when AddrLength is 0, and ExtractSockAddr
                    //  dereferences it immediately, so this has to be checked before calling it.
                    //
                    response.Result = -1;
                    response.ResponseErrno = Mapping::NuttxErrno(EFAULT);
                }
                else
                {
                    bool addressMalformed = false;
                    Esp32Messaging::SockAddr *socketAddress = Encoders::ExtractSockAddr(request->Addr, request->AddrLength, &addressMalformed);
                    if (socketAddress)
                    {
                        struct sockaddr_in sa = {};
                        int32_t family = 0;
                        errno = 0;
                        if ((Mapping::GetEspValue(Mapping::AddressFamily, socketAddress->Family, &family) == 0) && (family == AF_INET))
                        {
                            sa.sin_family = static_cast<uint8_t>(static_cast<uint32_t>(family) & 0xffU);
                            sa.sin_port = socketAddress->Port;
                            memcpy(&sa.sin_addr, &socketAddress->Ip4Address, sizeof(sa.sin_addr));
                            sa.sin_len = sizeof(struct sockaddr_in);
                            TRACE_MESSAGE("Connect: Connecting socket: %ld", request->SocketHandle);
                            TRACE_MESSAGE("Connect: Family: %d", sa.sin_family);
                            TRACE_MESSAGE("Connect: IP address: %s", Utils::Ipv4AddressToString(sa.sin_addr.s_addr).c_str());
                            TRACE_MESSAGE("Connect: Port: %d", ntohs(sa.sin_port));
                            int descriptor = -1;
                            if (FindSocket(request->SocketHandle, &descriptor))
                            {
                                response.Result = connect(descriptor, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
                            }
                            else
                            {
                                response.Result = -1;
                                errno = EBADF;
                            }
                            if (response.Result != 0)
                            {
                                TRACE_MESSAGE("Connect: Error code: %d - %s", errno, strerror(errno));
                                response.ResponseErrno = Mapping::NuttxErrno(errno);
                            }
                        }
                        else
                        {
                            response.Result = -1;
                            response.ResponseErrno = Mapping::NuttxErrno(EAFNOSUPPORT);
                        }
                        Utils::DeleteAndNullifyPointer(socketAddress);
                    }
                    else
                    {
                        result = addressMalformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
                    }
                }
                Encoders::FreeConnectRequest(&request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->PayloadLength = 0;
        message->Payload = nullptr;

        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload != nullptr)
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
        else
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Connect: Exit");
}

/**
 *  @brief Expose the POSIX freeaddrinfo method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the freeaddrinfo method.
 */
void WiFiRequestHandler::FreeAddrInfo(void * const vpMessage)
{
    TRACE_MESSAGE("FreeAddrInfo: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("FreeAddrInfo: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("FreeAddrInfo: Exit");
        return;
    }

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("FreeAddrInfo: Received a message with a null payload.");
        message->StatusCode = StatusCodes::InvalidRequest;
    }
    else
    {
        bool malformed = false;
        Esp32Messaging::FreeAddrInfoRequest *request = Encoders::ExtractFreeAddrInfoRequest(message->Payload, message->PayloadLength, &malformed);

        if (request != nullptr)
        {
            struct addrinfo *addressInformation = TakeAddrInfoHandle(request->AddrInfoAddress);
            if (addressInformation != nullptr)
            {
                freeaddrinfo(addressInformation);
                message->StatusCode = StatusCodes::CompletedOk;
            }
            else
            {
                //
                //  The handle is not one this instance currently holds - never issued,
                //  already freed, or held over an ESP32 restart.  There is nothing safe
                //  to free, so the request is refused rather than trusting the value.
                //
                ERROR_MESSAGE("FreeAddrInfo: Handle %" PRIu32 " is not held; refusing the request.", request->AddrInfoAddress);
                message->StatusCode = StatusCodes::InvalidRequest;
            }
            Utils::DeleteAndNullifyPointer(request);
        }
        else
        {
            message->StatusCode = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
        }
    }

    message->DeletePayload();
    message->MessageType = MessageTypes::Response;

    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("FreeAddrInfo: Exit");
}

/**
 * @brief Process the SO_SNDTIMEO and SO_SNDTIMEO get socket option.
 *
 * @param socketHandle Socket handle for getsockopt.
 * @param level Protocol level at which the option resides.
 * @param optionName Option name for which the value should be retrieved.
 * @param response Reference to the GetSockOptResponse object to be populated.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetSendReceiveOption(const int socketHandle, const int level, const int optionName, Esp32Messaging::GetSockOptResponse &response)
{
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    Esp32Messaging::TimeVal esp_tv = {};
    struct timeval timeOut = {};

    socklen_t optionLength = sizeof(struct timeval);
    response.Result = getsockopt(socketHandle, level, optionName, static_cast<void *>(&timeOut), &optionLength);

    esp_tv.TvSec = timeOut.tv_sec;
    esp_tv.TvUsec = timeOut.tv_usec;
    response.OptionValueLength = Encoders::EncodedTimeValBufferSize(&esp_tv);
    response.OptionValue = static_cast<uint8_t *>(pvPortMalloc(response.OptionValueLength));
    if (response.OptionValue == nullptr)
    {
        response.ResponseErrno = Mapping::NuttxErrno(ENOBUFS);
        response.Result = -1;
        response.OptionValueLength = 0;
        result = StatusCodes::EspOutOfMemory;
    }
    else
    {
        Encoders::EncodeTimeVal(&esp_tv, response.OptionValue);
    }

    return (result);
}

/**
 * @brief Process the SO_LINGER get socket option.
 *
 * @param socketHandle Socket handle for getsockopt.
 * @param level Protocol level at which the option resides.
 * @param optionName Option name for which the value should be retrieved.
 * @param response Reference to the GetSockOptResponse object to be populated.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetLingerOption(const int socket, const int level, const int optionName, Esp32Messaging::GetSockOptResponse &response)
{
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    Esp32Messaging::Linger esp_lv = {};
    struct linger lingerOut = {};

    socklen_t optionLength = sizeof(struct linger);
    response.Result = getsockopt(socket, level, optionName, static_cast<void *>(&lingerOut), &optionLength);

    esp_lv.LLinger = lingerOut.l_linger;
    esp_lv.LOnOff = lingerOut.l_onoff;
    response.OptionValueLength = Encoders::EncodedLingerBufferSize(&esp_lv);
    response.OptionValue = static_cast<uint8_t *>(pvPortMalloc(response.OptionValueLength));
    if (response.OptionValue == nullptr)
    {
        response.ResponseErrno = Mapping::NuttxErrno(ENOBUFS);
        response.Result = -1;
        response.OptionValueLength = 0;
        result = StatusCodes::EspOutOfMemory;
    }
    else
    {
        Encoders::EncodeLinger(&esp_lv, response.OptionValue);
    }

    return (result);
}

/**
 * @brief Process a get socket option with an integer value (SO_RCVBUF and TCP_NODELAY).
 *
 * @param socket Socket handle for getsockopt.
 * @param level Protocol level at which the option resides.
 * @param optionName Option name for which the value should be retrieved.
 * @param response Reference to the GetSockOptResponse object to be populated.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetIntegerOption(const int socket, const int level, const int optionName, Esp32Messaging::GetSockOptResponse &response)
{
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    Esp32Messaging::IntegerResponse esp_iv = {};

    int optionValue = 0;
    socklen_t optionLength = sizeof(int);
    response.Result = getsockopt(socket, level, optionName, static_cast<void *>(&optionValue), &optionLength);
    response.ResponseErrno = (response.Result == 0) ? 0 : Mapping::NuttxErrno(errno);

    esp_iv.Result = optionValue;
    response.OptionValueLength = Encoders::EncodedIntegerResponseBufferSize(&esp_iv);
    response.OptionValue = static_cast<uint8_t *>(pvPortMalloc(response.OptionValueLength));
    if (response.OptionValue == nullptr)
    {
        response.ResponseErrno = Mapping::NuttxErrno(ENOBUFS);
        response.Result = -1;
        response.OptionValueLength = 0;
        result = StatusCodes::EspOutOfMemory;
    }
    else
    {
        Encoders::EncodeIntegerResponse(&esp_iv, response.OptionValue);
    }

    return (result);
}

/**
 * @brief Process the SO_ERROR get socket option (pending socket error).
 *
 * Used to complete a non-blocking connect: once the socket polls writable, the
 * F7/.NET reads SO_ERROR to obtain the final connect result (0 = connected).
 * The value is itself an errno, so it is mapped ESP->NuttX (0 stays 0) so the
 * F7/.NET interprets it consistently with every other errno on the wire.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetErrorOption(const int socket, const int level, const int optionName, Esp32Messaging::GetSockOptResponse &response)
{
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    Esp32Messaging::IntegerResponse esp_iv = {};

    int optionValue = 0;
    socklen_t optionLength = sizeof(int);
    response.Result = getsockopt(socket, level, optionName, static_cast<void *>(&optionValue), &optionLength);
    if (response.Result == 0)
    {
        response.ResponseErrno = 0;
    }
    else
    {
        response.ResponseErrno = Mapping::NuttxErrno(errno);
    }

    esp_iv.Result = (optionValue == 0) ? 0 : Mapping::NuttxErrno(optionValue);
    response.OptionValueLength = Encoders::EncodedIntegerResponseBufferSize(&esp_iv);
    response.OptionValue = static_cast<uint8_t *>(pvPortMalloc(response.OptionValueLength));
    if (response.OptionValue == nullptr)
    {
        response.ResponseErrno = Mapping::NuttxErrno(ENOBUFS);
        response.Result = -1;
        response.OptionValueLength = 0;
        result = StatusCodes::EspOutOfMemory;
    }
    else
    {
        Encoders::EncodeIntegerResponse(&esp_iv, response.OptionValue);
    }

    return (result);
}

/**
 * @brief Read a SOL_SOCKET option for GetSockOpt.
 *
 * @param descriptor Descriptor of the socket to read the option from.
 * @param optionName Option name for which the value should be retrieved.
 * @param response Reference to the GetSockOptResponse object to be populated.  It is left alone
 *  for an option that is not implemented, so the caller sets the error to report first.
 *
 * @return StatusCodes::StatusCodes Status of the request.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetSocketLevelOption(const int descriptor, const int optionName, Esp32Messaging::GetSockOptResponse &response)
{
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    switch (optionName)
    {
        case SO_SNDTIMEO:   /* Get the send timeout */
        case SO_RCVTIMEO:   /* Get the receive timeout */
            result = GetSendReceiveOption(descriptor, SOL_SOCKET, optionName, response);
            break;
        case SO_LINGER:     /* Linger on close if data present */
            result = GetLingerOption(descriptor, SOL_SOCKET, optionName, response);
            break;
        case SO_RCVBUF:     /* Get the receive buffer size */
            result = GetIntegerOption(descriptor, SOL_SOCKET, optionName, response);
            break;
        case SO_ACCEPTCONN: /* Socket has had listen() */
            TRACE_MESSAGE("GetSockOpt: Implement SO_ACCEPTCONN");
            break;
        case SO_DONTLINGER: /* Don't linger on close if data present */
            TRACE_MESSAGE("GetSockOpt: Implement SO_DONTLINGER");
            break;
        case SO_ERROR:      /* Get error status and clear (non-blocking connect result) */
            result = GetErrorOption(descriptor, SOL_SOCKET, optionName, response);
            break;
        case SO_TYPE:       /* Get socket type */
            TRACE_MESSAGE("GetSockOpt: Implement SO_TYPE");
            break;
        case SO_NO_CHECK:   /* Don't create UDP checksum */
            TRACE_MESSAGE("GetSockOpt: Implement SO_NO_CHECK");
            break;
        default:
            TRACE_MESSAGE("GetSockOpt: Unknown option: %d", optionName);
            break;
    }

    return (result);
}

/**
 * @brief Process the getsockopt request from the STM32.
 *
 *  The option is looked up by level, because the SO_* and TCP_* values overlap on the ESP32
 *  (SO_DEBUG and TCP_NODELAY are both 1).
 *
 * @param request Request from the STM32.
 * @param response Reference to the GetSockOptResponse object to be populated.
 *
 * @return StatusCodes::StatusCodes Status of the request.
 */
StatusCodes::StatusCodes WiFiRequestHandler::GetSockOpt(const Esp32Messaging::GetSockOptRequest * const request, Esp32Messaging::GetSockOptResponse &response)
{
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;
    int32_t level = 0;
    int32_t optionName = 0;

    response.Result = -1;
    response.ResponseErrno = Mapping::NuttxErrno(ENOPROTOOPT);

    if (Mapping::GetEspValue(Mapping::SocketLevel, request->Level, &level) < 0)
    {
        TRACE_MESSAGE("GetSockOpt: Unknown level: 0x%" PRIx32, static_cast<uint32_t>(request->Level));
    }
    else
    {
        if (Mapping::GetEspValue(level == SOL_SOCKET ? Mapping::SocketOptions : Mapping::TCPOptions, request->OptionName, &optionName) < 0)
        {
            TRACE_MESSAGE("GetSockOpt: Unknown option: %" PRIi32, request->OptionName);
        }
        else
        {
            TRACE_MESSAGE("GetSockOpt: Getting socket option level 0x%" PRIx32 ", option name 0x%" PRIx32 " for socket %" PRIi32, static_cast<uint32_t>(level), static_cast<uint32_t>(optionName), request->SocketHandle);
            int descriptor = -1;
            if (!FindSocket(request->SocketHandle, &descriptor))
            {
                //
                //  No option is read for a handle this handler did not issue.
                //
                response.ResponseErrno = Mapping::NuttxErrno(EBADF);
            }
            else
            {
                switch (level)
                {
                    case SOL_SOCKET:
                        result = GetSocketLevelOption(descriptor, optionName, response);
                        break;
                    case IPPROTO_TCP:
                        if (optionName == TCP_NODELAY)
                        {
                            result = GetIntegerOption(descriptor, level, optionName, response);
                        }
                        break;
                    default:
                        TRACE_MESSAGE("GetSockOpt: Cannot process option level: 0x%" PRIx32, static_cast<uint32_t>(request->Level));
                        break;
                }
            }
        }
    }

    return (result);
}

/**
 *  @brief Expose the POSIX getsockopt method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the getsockopt method.
 */
void WiFiRequestHandler::GetSockOpt(void * const vpMessage)
{
    TRACE_MESSAGE("GetSockOpt: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("GetSockOpt: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("GetSockOpt: Exit");
        return;
    }

    Esp32Messaging::GetSockOptResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("GetSockOpt: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::GetSockOptRequest *request = Encoders::ExtractGetSockOptRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                result = GetSockOpt(request, response);
            }
            else
            {
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(malformed ? EINVAL : ENOMEM);
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
            TRACE_MESSAGE("GetSockOpt: Result: %" PRIi32 ", errno: %" PRIi32 " - %s", response.Result, response.ResponseErrno, strerror(response.ResponseErrno));
            Utils::DeleteAndNullifyPointer(request);
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedGetSockOptResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload != nullptr)
        {
            Encoders::EncodeGetSockOptResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
        else
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
    }
    Utils::DeleteAndNullifyPointer(response.OptionValue);

    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("GetSockOpt: Exit");
}

/**
 * @brief Extract an encoded integer setsockopt option value.
 *
 * @param data
 *      Source of the socket option data (the option value).
 *
 * @param dataLength
 *      Number of bytes in the option value.
 *
 * @param length
 *      Pointer to a socklen_t object to take the length of the extracted option value.
 *
 * @return uint8_t*
 *      Pointer to the extracted option value (integer) or nullptr if there was a problem.
 */
uint8_t *WiFiRequestHandler::ExtractIntegerSocketOptionValue(const uint8_t * const data, const uint32_t dataLength, socklen_t * const length)
{
    uint8_t *result = nullptr;

    if (length != nullptr)
    {
        *length = 0;
        //
        //  The value is 4 bytes on the wire, and the request can declare fewer (issue #226).
        //
        if ((data != nullptr) && (dataLength >= sizeof(int32_t)))
        {
            int *intVal = reinterpret_cast<int *>(pvPortMalloc(sizeof(int)));
            if (intVal != nullptr)
            {
                *intVal = Encoders::ExtractInt32(data);
                *length = sizeof(*intVal);
            }
            result = reinterpret_cast<uint8_t *>(intVal);
        }
    }

    return (result);
}

/**
 * @brief Setup the socket value and length for calls to SetSockOpt.
 *
 * @param name
 *      Name of the option to decode.
 *
 * @param optionValue
 *      Pointer to the source data.
 *
 * @param optionValueLength
 *      Number of bytes in the option value.
 *
 * @param length
 *      Pointer to a socklen_t object to take the length of the option value.
 *
 * @param errorNumber
 *      Set to the errno to report when the option value is refused: EDOM for a timeout lwIP
 *      cannot hold.  Left alone otherwise.
 *
 * @return uint8_t *
 *      Pointer the the decoded option value, or nullptr if it was refused or the option is not
 *      supported.
 */
uint8_t *WiFiRequestHandler::GetSocketOptionValue(const int name, const uint8_t * const optionValue, const uint32_t optionValueLength, socklen_t * const length, int * const errorNumber)
{
    //
    //  POSIX limits tv_usec to less than a second.  lwIP turns the timeout into milliseconds in a
    //  long, tv_sec * 1000 + tv_usec / 1000, so tv_sec must leave room for the 999 milliseconds
    //  tv_usec can add.
    //
    constexpr uint32_t MICROSECONDS_PER_SECOND = 1000000;
    constexpr auto MAXIMUM_TIMEOUT_SECONDS = static_cast<uint32_t>((std::numeric_limits<long>::max() - 999) / 1000);

    TRACE_MESSAGE("GetSocketOptionValue: Enter");

    uint8_t *result = nullptr;
    if (length != nullptr)
    {
        switch (name)
        {
            case SO_SNDTIMEO: /* Set the send timeout */
            case SO_RCVTIMEO: /* Set the receive timeout */
                {
                    auto *value = static_cast<struct timeval *>(pvPortMalloc(sizeof(struct timeval)));
                    if (value != nullptr)
                    {
                        Esp32Messaging::TimeVal *tv = Encoders::ExtractTimeVal(optionValue, optionValueLength);
                        if (tv == nullptr)
                        {
                            *length = 0;
                            Utils::DeleteAndNullifyPointer(value);
                        }
                        else
                        {
                            if ((tv->TvUsec >= MICROSECONDS_PER_SECOND) || (tv->TvSec > MAXIMUM_TIMEOUT_SECONDS))
                            {
                                TRACE_MESSAGE("GetSocketOptionValue: Timeout of %" PRIu32 " s and %" PRIu32 " us refused", tv->TvSec, tv->TvUsec);
                                *length = 0;
                                *errorNumber = EDOM;
                                Utils::DeleteAndNullifyPointer(value);
                            }
                            else
                            {
                                value->tv_sec = tv->TvSec;
                                value->tv_usec = static_cast<suseconds_t>(tv->TvUsec);
                                result = reinterpret_cast<uint8_t *>(value);
                                *length = sizeof(struct timeval);
                            }
                            Utils::DeleteAndNullifyPointer(tv);
                        }
                    }
                }
                break;
            case SO_REUSEADDR:  /* Reuse local addresses when binding */
            case SO_RCVBUF:     /* Set the receive buffer size */
                result = ExtractIntegerSocketOptionValue(optionValue, optionValueLength, length);
                break;
            case SO_LINGER:     /* Linger on close if data present */
                TRACE_MESSAGE("SetSockOpt: Implement SO_LINGER");
                break;
            case SO_ACCEPTCONN: /* Socket has had listen() */
                TRACE_MESSAGE("SetSockOpt: Implement SO_ACCEPTCONN");
                break;
            case SO_DONTLINGER: /* Don't linger on close if data present */
                TRACE_MESSAGE("SetSockOpt: Implement SO_DONTLINGER");
                break;
            case SO_ERROR:      /* Get error status and clear */
                TRACE_MESSAGE("SetSockOpt: Implement SO_ERROR");
                break;
            case SO_TYPE:       /* Get socket type */
                TRACE_MESSAGE("SetSockOpt: Implement SO_TYPE");
                break;
            case SO_NO_CHECK:   /* Don't create UDP checksum */
                TRACE_MESSAGE("SetSockOpt: Implement SO_NO_CHECK");
                break;
            case SO_BROADCAST:
                TRACE_MESSAGE("SetSockOpt: Implement SO_BROADCAST");
                break;
            case SO_KEEPALIVE:
                TRACE_MESSAGE("SetSockOpt: Implement SO_KEEPALIVE");
                break;
            default:
                break;
        }
    }

    TRACE_MESSAGE("GetSocketOptionValue: Exit");

    return (result);
}

/**
 * @brief Setup the TCP value and length for calls to SetSockOpt.
 *
 * @param name
 *      Name of the option to decode.
 *
 * @param optionValue
 *      Pointer to the source data.
 *
 * @param optionValueLength
 *      Number of bytes in the option value.
 *
 * @param length
 *      Pointer to a socklen_t object to take the length of the option value.
 *
 * @return uint8_t *
 *      Pointer the the decoded option value.
 */
uint8_t *WiFiRequestHandler::GetTcpOptionValue(const int name, const uint8_t * const optionValue, const uint32_t optionValueLength, socklen_t * const length)
{
    TRACE_MESSAGE("GetTcpOptionValue: Enter");

    uint8_t *result = nullptr;

    if (length != nullptr)
    {
        if (name == TCP_NODELAY)
        {
            result = ExtractIntegerSocketOptionValue(optionValue, optionValueLength, length);
        }
        else
        {
            *length = 0;
        }
    }

    TRACE_MESSAGE("GetTcpOptionValue: Exit");

    return (result);
}

/**
 * @brief Process the setsockopt request from the STM32.
 *
 * @param request Request from the STM32.
 * @param response Response to the STM32.
 *
 * @return StatusCodes::StatusCodes Status of the request.
 */
StatusCodes::StatusCodes WiFiRequestHandler::SetSockOpt(const Esp32Messaging::SetSockOptRequest * const request, Esp32Messaging::IntegerAndErrnoResponse &response)
{
    void *optionValue = nullptr;
    socklen_t optionLength = 0;
    int32_t level = 0;
    int optionError = ENOPROTOOPT;

    if (Mapping::GetEspValue(Mapping::SocketLevel, request->Level, &level) < 0)
    {
        TRACE_MESSAGE("SetSockOpt: Unknown level: 0x%" PRIx32, request->Level);
        response.Result = -1;
        response.ResponseErrno = Mapping::NuttxErrno(ENOPROTOOPT);
    }
    else
    {
        int32_t optionName = 0;
        if (Mapping::GetEspValue(level == SOL_SOCKET ? Mapping::SocketOptions : Mapping::TCPOptions, request->OptionName, &optionName) < 0)
        {
            TRACE_MESSAGE("SetSockOpt: Unknown option name: 0x%x", static_cast<uint>(request->OptionName));
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENOPROTOOPT);
        }
        else
        {
            switch (level)
            {
                case SOL_SOCKET:
                    optionValue = GetSocketOptionValue(optionName, request->OptionValue, request->OptionValueLength, &optionLength, &optionError);
                    break;
                case IPPROTO_TCP:
                    optionValue = GetTcpOptionValue(optionName, request->OptionValue, request->OptionValueLength, &optionLength);
                    break;
                default:
                    TRACE_MESSAGE("SetSockOpt: Cannot process option level: 0x%x", static_cast<uint>(request->Level));
                    break;
            }
            if (optionValue != nullptr)
            {
                TRACE_MESSAGE("SetSockOpt: Setting socket option level to 0x%x, option name 0x%x for socket %ld", static_cast<uint>(level), static_cast<uint>(optionName), request->SocketHandle);
                int descriptor = -1;
                if (FindSocket(request->SocketHandle, &descriptor))
                {
                    response.Result = setsockopt(descriptor, level, optionName, optionValue, optionLength);
                }
                else
                {
                    response.Result = -1;
                    errno = EBADF;
                }
                Utils::DeleteAndNullifyPointer(optionValue);
                if (response.Result != 0)
                {
                    response.ResponseErrno = Mapping::NuttxErrno(errno);
                }
            }
            else
            {
                //
                //  GetSocketOptionValue/GetTcpOptionValue return nullptr for a recognised but
                //  unimplemented option, or an unsupported level, which is ENOPROTOOPT, and for
                //  a value they refuse, which GetSocketOptionValue reports in optionError.
                //
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(optionError);
            }
        }
    }

    TRACE_MESSAGE("SetSockOpt: Result: %ld, errno: %ld - %s", response.Result, response.ResponseErrno, strerror(response.ResponseErrno));
    return (StatusCodes::CompletedOk);
}

/**
 *  @brief Expose the POSIX setsockopt method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the setsockopt method.
 */
void WiFiRequestHandler::SetSockOpt(void * const vpMessage)
{
    TRACE_MESSAGE("SetSockOpt: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("SetSockOpt: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("SetSockOpt: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("SetSockOpt: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::SetSockOptRequest *request = Encoders::ExtractSetSockOptRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                result = SetSockOpt(request, response);
            }
            else
            {
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(malformed ? EINVAL : ENOMEM);
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }

            Encoders::FreeSetSockOptRequest(&request);
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();
    if (result != StatusCodes::CompletedOk)
    {
        message->PayloadLength = 0;
        message->Payload = nullptr;
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("SetSockOpt: Exit");
}

/**
 *  @brief Expose the POSIX close method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the close method.
 */
void WiFiRequestHandler::Close(void * const vpMessage)
{
    TRACE_MESSAGE("Close: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Close: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Close: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Close: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::CloseRequest *request = Encoders::ExtractCloseRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                int descriptor = -1;
                if (FindSocket(request->SocketHandle, &descriptor))
                {
                    response.Result = close(descriptor);
                    //
                    //  The descriptor is released whether or not close() reports an error, so
                    //  the handle is forgotten either way; lwIP may reuse the number next.
                    //
                    ReleaseSocket(request->SocketHandle);
                }
                else
                {
                    response.Result = -1;
                    errno = EBADF;
                }
                if (response.Result < 0)
                {
                    response.ResponseErrno = Mapping::NuttxErrno(errno);
                }
                Utils::DeleteAndNullifyPointer(request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();
    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    //
    //  Every other handler in this file responds on both paths; a reply has to be sent
    //  here too, or the STM32 blocks forever waiting for one and this Message leaks.
    //
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Close: Exit");
}

/**
 *  @brief Expose the POSIX send method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the send method.
 */
void WiFiRequestHandler::Send(void * const vpMessage)
{
    TRACE_MESSAGE("Send: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Send: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Send: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Send: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::SendRequest *request = Encoders::ExtractSendRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                //
                //  Length is the wire field passed to send(); Buffer is allocated with
                //  BufferLength bytes.  Nothing upstream ties the two together, so a
                //  declared Length past the end of the allocation is rejected here rather
                //  than read past the end of the heap block and transmitted (issue #238).
                //
                if ((request->Length < 0) || std::cmp_greater(request->Length, request->BufferLength))
                {
                    ERROR_MESSAGE("Send: declared length %" PRIi32 " is either negative or exceeds the allocated buffer of %" PRIu32 " bytes.", request->Length, request->BufferLength);
                    result = StatusCodes::InvalidRequest;
                }
                else
                {
                    int32_t mappedFlags = 0;
                    response.ResponseErrno = 0;
                    response.Result = Mapping::GetEspFlagValue(Mapping::MessageFlags, request->Flags, &mappedFlags);
                    if (response.Result == 0)
                    {
                        int descriptor = -1;
                        if (FindSocket(request->SocketHandle, &descriptor))
                        {
                            response.Result = send(descriptor, request->Buffer, request->Length, mappedFlags);
                        }
                        else
                        {
                            response.Result = -1;
                            errno = EBADF;
                        }
                        if (response.Result < 0)
                        {
                            response.ResponseErrno = Mapping::NuttxErrno(errno);
                        }
                    }
                    else
                    {
                        response.ResponseErrno = Mapping::NuttxErrno(EFAULT);
                    }

                    TRACE_MESSAGE("Send: Sent %" PRIi32 " bytes.", request->Length);
                    if (request->Buffer && (request->Length > 0))
                    {
                        TRACE_HEX_BUFFER(request->Buffer, request->Length);
                    }
                    TRACE_MESSAGE("Send: Result: %" PRIi32 ", errno: %" PRIi32 " - %s", response.Result, response.ResponseErrno, strerror(response.ResponseErrno));
                }
                Encoders::FreeSendRequest(&request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();
    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Send: Exit");
}

/**
 * @brief Provide a mechanism for the STM32 to call the sendto method.
 *
 * @param request Request from the STM32.
 * @param response Response to the STM32.
 */
StatusCodes::StatusCodes WiFiRequestHandler::SendTo(const Esp32Messaging::SendToRequest *request, Esp32Messaging::IntegerAndErrnoResponse &response)
{
    int32_t mappedFlags = 0;
    response.ResponseErrno = 0;
    response.Result = Mapping::GetEspFlagValue(Mapping::MessageFlags, request->Flags, &mappedFlags);
    if (response.Result == 0)
    {
        Esp32Messaging::SockAddr *socketAddress = nullptr;
        int32_t family = 0;
        if (request->DestinationAddress)
        {
            bool addressMalformed = false;
            socketAddress = Encoders::ExtractSockAddr(request->DestinationAddress, request->DestinationAddressLength, &addressMalformed);
            if (socketAddress)
            {
                Mapping::GetEspValue(Mapping::AddressFamily, socketAddress->Family, &family);
                TRACE_MESSAGE("SendTo: Mapping request family %" PRIu8 " to ESP family %" PRIi32, socketAddress->Family, family);
            }
            else
            {
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(addressMalformed ? EINVAL : ENOMEM);
                return (addressMalformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory);
            }
        }

        struct sockaddr_in sa = {};
        struct sockaddr *psa = nullptr;
        size_t lenSa = 0;
        bool destinationUsable = true;
        int destinationErrno = EFAULT;
        if (request->DestinationAddressLength != 0)
        {
            if (request->DestinationAddress == nullptr)
            {
                //
                //  A destination was supplied but could not be decoded at all.  Sending
                //  anyway would either fail with a confusing errno (unconnected socket) or
                //  silently reach whatever peer the socket happens to already be connected
                //  to (connected socket).
                //
                destinationUsable = false;
                destinationErrno = EFAULT;
            }
            else
            {
                if (family != AF_INET)
                {
                    //
                    //  A destination was supplied but names an address family this handler
                    //  cannot decode.  Socket() refuses to create anything but an AF_INET
                    //  socket, so this can only happen for a malformed request.
                    //
                    destinationUsable = false;
                    destinationErrno = EAFNOSUPPORT;
                }
                else
                {
                    sa.sin_family = static_cast<unsigned char>(static_cast<uint32_t>(family) & 0xffU);

                    sa.sin_port = socketAddress->Port;
                    memcpy(&sa.sin_addr, &socketAddress->Ip4Address, sizeof(sa.sin_addr));
                    sa.sin_len = sizeof(sa);
                    psa = reinterpret_cast<struct sockaddr *>(&sa);
                    lenSa = sizeof(sa);
                    TRACE_MESSAGE("SendTo: Connecting socket: %" PRIi32, request->SocketHandle);
                    TRACE_MESSAGE("SendTo: Family: %" PRIi32, static_cast<int32_t>(sa.sin_family));
                    TRACE_MESSAGE("SendTo: IP address: %s", Utils::Ipv4AddressToString(sa.sin_addr.s_addr).c_str());
                    TRACE_MESSAGE("SendTo: Port: %" PRIi32, static_cast<int32_t>(ntohs(sa.sin_port)));
                }
            }
        }

        if (destinationUsable)
        {
            int descriptor = -1;
            if (FindSocket(request->SocketHandle, &descriptor))
            {
                response.Result = sendto(descriptor, request->Buffer, request->Length, mappedFlags, psa, lenSa);
            }
            else
            {
                response.Result = -1;
                errno = EBADF;
            }

            if (response.Result < 0)
            {
                response.ResponseErrno = Mapping::NuttxErrno(errno);
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(destinationErrno);
        }
        Utils::DeleteAndNullifyPointer(socketAddress);
    }
    else
    {
        response.Result = -1;
        response.ResponseErrno = Mapping::NuttxErrno(EFAULT);
        return (StatusCodes::Failure);
    }
    return (StatusCodes::CompletedOk);
}

/**
 *  @brief Expose the POSIX sendto method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the sendto method.
 */
void WiFiRequestHandler::SendTo(void * const vpMessage)
{
    TRACE_MESSAGE("SendTo: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("SendTo: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("SendTo: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("SendTo: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::SendToRequest *request = Encoders::ExtractSendToRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                //
                //  Length is the wire field passed to sendto(); Buffer is allocated with
                //  BufferLength bytes.  Nothing upstream ties the two together, so a
                //  declared Length past the end of the allocation is rejected here rather
                //  than read past the end of the heap block and transmitted (issue #238).
                //
                if ((request->Length < 0) || std::cmp_greater(request->Length, request->BufferLength))
                {
                    ERROR_MESSAGE("SendTo: declared length %" PRIi32 " is either negative or exceeds the allocated buffer of %" PRIu32 " bytes.", request->Length, request->BufferLength);
                    result = StatusCodes::InvalidRequest;
                }
                else
                {
                    result = SendTo(request, response);
                    TRACE_MESSAGE("SendTo: Sent %" PRIi32 " bytes.", response.Result);
                    if (request->Buffer && (request->Length > 0))
                    {
                        TRACE_HEX_BUFFER(request->Buffer, request->Length);
                    }
                    TRACE_MESSAGE("SendTo: Result: %" PRIi32 ", errno: %" PRIi32 " - %s", response.Result, response.ResponseErrno, strerror(response.ResponseErrno));
                }
                Encoders::FreeSendToRequest(&request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }
    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("SendTo: Exit");
}

/**
 *  @brief Process the recvfrom request from the STM32.
 *
 *  @param request Request from the STM32.
 *  @param response Response to the STM32.
 *  @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
 *          StatusCodes::InvalidRequest if the requested length is out of range,
 *          StatusCodes::EspOutOfMemory if memory allocation fails.
 */
StatusCodes::StatusCodes WiFiRequestHandler::RecvFrom(const Esp32Messaging::RecvFromRequest *request, Esp32Messaging::RecvFromResponse &response)
{
    if ((request->Length < 0) || std::cmp_greater(request->Length, Message::MAXIMUM_PAYLOAD_LENGTH))
    {
        ERROR_MESSAGE("RecvFrom: requested length %" PRIi32 " is out of range.", request->Length);
        response.Result = -1;
        response.ResponseErrno = Mapping::NuttxErrno(EINVAL);
        return (StatusCodes::InvalidRequest);
    }

    int32_t mappedFlags = 0;
    response.Result = Mapping::GetEspFlagValue(Mapping::MessageFlags, request->Flags, &mappedFlags);
    if (response.Result == 0)
    {
        TRACE_MESSAGE("Requesting %" PRIi32 " bytes from socket handle %" PRIi32, request->Length, request->SocketHandle);
        struct sockaddr_in *sa = nullptr;
        socklen_t len;
        if (request->GetSourceAddress != 0)
        {
            sa = static_cast<struct sockaddr_in *>(pvPortMalloc(sizeof(struct sockaddr_in)));
            if (sa == nullptr)
            {
                response.Buffer = nullptr;
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
                return (StatusCodes::EspOutOfMemory);
            }
            memset(sa, 0, sizeof(struct sockaddr_in));
            len = sizeof(struct sockaddr_in);
        }
        response.Buffer = static_cast<uint8_t *>(pvPortMalloc(request->Length));
        if (response.Buffer == nullptr)
        {
            response.Buffer = nullptr;
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
            Utils::DeleteAndNullifyPointer(sa);
            return (StatusCodes::EspOutOfMemory);
        }
        int descriptor = -1;
        if (FindSocket(request->SocketHandle, &descriptor))
        {
            response.Result = recvfrom(descriptor, response.Buffer, request->Length, mappedFlags, reinterpret_cast<struct sockaddr *>(sa), (sa == nullptr) ? NULL : &len);
        }
        else
        {
            response.Result = -1;
            errno = EBADF;
        }

        if (response.Result < 0)
        {
            response.ResponseErrno = Mapping::NuttxErrno(errno);
        }
        else
        {
            if (request->GetSourceAddress != 0)
            {
                Esp32Messaging::SockAddr socketAddress = {};
                Mapping::GetStmValue(Mapping::AddressFamily, sa->sin_family, reinterpret_cast<int8_t *>(&socketAddress.Family));
                memcpy(&socketAddress.Ip4Address, &sa->sin_addr, sizeof(sa->sin_addr));
                socketAddress.Port = sa->sin_port;
                response.SourceAddressLength = Encoders::EncodedSockAddrBufferSize(&socketAddress);
                response.SourceAddress = static_cast<uint8_t *>(pvPortMalloc(response.SourceAddressLength));
                if (response.SourceAddress == nullptr)
                {
                    response.SourceAddressLength = 0;
                    response.SourceAddressLen = 0;
                    response.Result = -1;
                    response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
                    Utils::DeleteAndNullifyPointer(sa);
                    return (StatusCodes::EspOutOfMemory);
                }
                Encoders::EncodeSockAddr(&socketAddress, response.SourceAddress);
            }
            else
            {
                response.SourceAddress = nullptr;
                response.SourceAddressLength = 0;
                response.SourceAddressLen = 0;
            }
            response.BufferLength = response.Result;
        }

        if (sa != nullptr)
        {
            Utils::DeleteAndNullifyPointer(sa);
        }
    }
    else
    {
        response.ResponseErrno = Mapping::NuttxErrno(EFAULT);
    }
    TRACE_MESSAGE("RecvFrom: Received %" PRIi32 " bytes.", response.Result);
    if (response.Buffer && (response.BufferLength > 0))
    {
        TRACE_HEX_BUFFER(response.Buffer, response.Result);
    }
    TRACE_MESSAGE("RecvFrom: Result: %" PRIi32 ", errno: %" PRIi32 " - %s", response.Result, response.ResponseErrno, strerror(response.ResponseErrno));
    return (StatusCodes::CompletedOk);
}

/**
 *  @brief Expose the POSIX recvfrom method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the recvfrom method.
 */
void WiFiRequestHandler::RecvFrom(void * const vpMessage)
{
    TRACE_MESSAGE("RecvFrom: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("RecvFrom: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("RecvFrom: Exit");
        return;
    }

    Esp32Messaging::RecvFromResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("RecvFrom: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::RecvFromRequest *request = Encoders::ExtractRecvFromRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                result = RecvFrom(request, response);
                Utils::DeleteAndNullifyPointer(request);
            }
            else
            {
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(malformed ? EINVAL : ENOMEM);
                if (malformed)
                {
                    result = StatusCodes::InvalidRequest;
                }
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->PayloadLength = 0;
        message->Payload = nullptr;
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedRecvFromResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeRecvFromResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }

    Utils::DeleteAndNullifyPointer(response.Buffer);
    Utils::DeleteAndNullifyPointer(response.SourceAddress);

    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("RecvFrom: Exit");
}

/**
 *  @brief Decode the raw NuttX sockaddr bytes carried by a SendMsgRequest's
 *         Name field into a native sockaddr_in.
 *
 *  Unlike the addresses used by bind/connect/sendto (which are converted to
 *  the shared SockAddr wire format before transmission), sendmsg's msg_name
 *  is copied verbatim from the STM32's in-memory NuttX struct sockaddr_in:
 *
 *      sin_family (uint16, 2 bytes) | sin_port (2 bytes) | sin_addr (4 bytes) | sin_zero (8 bytes)
 *
 *  This must therefore be decoded field by field rather than via
 *  Encoders::ExtractSockAddr(), which expects the different SockAddr layout.
 *
 *  When length is 0 or raw is nullptr, outPsa is set to nullptr and outLen
 *  to 0 and 0 is returned (no address is a valid state).  Anything else that
 *  cannot be decoded into a usable AF_INET address - a length shorter than the
 *  16-byte structure above, or a family other than AF_INET - is reported as a
 *  failure instead of being silently treated as no address.
 *
 *  @param raw           Pointer to the raw NuttX sockaddr bytes, or nullptr.
 *  @param length        Byte length of the raw blob; 0 means no address.
 *  @param outSa         Caller-supplied sockaddr_in to fill on success.
 *  @param outPsa        Set to (struct sockaddr *)outSa, or nullptr.
 *  @param outLen        Set to sizeof(*outSa), or 0.
 *  @returns 0 if an address was decoded or none was supplied.  EFAULT if raw was
 *      supplied but was too short to be a real sockaddr.  EAFNOSUPPORT if it decoded
 *      but named a family other than AF_INET.
 */
static int MapMsgNameToSockAddr(const uint8_t * const raw, const uint32_t length, struct sockaddr_in *outSa, struct sockaddr **outPsa, socklen_t *outLen)
{
    //
    //  The full wire structure documented above is 16 bytes; anything shorter cannot
    //  be a real one.
    //
    const uint32_t NUTTX_SOCKADDR_IN_SIZE = 16;

    *outPsa = nullptr;
    *outLen = 0;
    if ((raw == nullptr) || (length == 0))
    {
        return (0);
    }
    if (length < NUTTX_SOCKADDR_IN_SIZE)
    {
        return (EFAULT);
    }
    int32_t family = 0;
    Mapping::GetEspValue(Mapping::AddressFamily, Encoders::ExtractUInt16(raw), &family);
    if (family != AF_INET)
    {
        return (EAFNOSUPPORT);
    }
    outSa->sin_family = static_cast<unsigned char>(static_cast<uint32_t>(family) & 0xffU);
    memcpy(&outSa->sin_port, raw + 2, sizeof(outSa->sin_port));
    memcpy(&outSa->sin_addr, raw + 4, sizeof(outSa->sin_addr));
    outSa->sin_len = sizeof(*outSa);
    *outPsa = reinterpret_cast<struct sockaddr *>(outSa);
    *outLen = sizeof(*outSa);
    return (0);
}

/**
 *  @brief Encode the source address returned by recvmsg into the raw NuttX
 *         sockaddr bytes expected in the response's SourceAddress field.
 *
 *  Mirrors MapMsgNameToSockAddr() in the opposite direction: NuttX's
 *  recvmsg() decode path copies the response's source address bytes
 *  verbatim into msg_name rather than going through the shared SockAddr
 *  wire format used by bind/connect/recvfrom, so this must produce the same
 *  raw layout that sendmsg's msg_name uses:
 *
 *      sin_family (uint16, 2 bytes) | sin_port (2 bytes) | sin_addr (4 bytes) | sin_zero (8 bytes)
 *
 *  On pvPortMalloc failure the address fields are zeroed so the response is
 *  still valid.
 *
 *  @param sa        sockaddr_in as filled by recvmsg.
 *  @param nameLen   mhdr.msg_namelen as returned by recvmsg.
 *  @param response  RecvMsgResponse to fill.
 */
static void EncodeSourceAddressToResponse(const struct sockaddr_in * const sa, const socklen_t nameLen, Esp32Messaging::RecvMsgResponse *response)
{
    int32_t family = 0;
    Mapping::GetStmValue(Mapping::AddressFamily, sa->sin_family, &family);

    response->SourceAddressLength = 16;
    response->SourceAddress = static_cast<uint8_t *>(pvPortMalloc(response->SourceAddressLength));
    if (response->SourceAddress == nullptr)
    {
        response->SourceAddressLength = 0;
        response->SourceAddressLen = 0;
    }
    else
    {
        memset(response->SourceAddress, 0, response->SourceAddressLength);
        Encoders::EncodeUInt16(static_cast<uint16_t>(family), response->SourceAddress);
        memcpy(response->SourceAddress + 2, &sa->sin_port, sizeof(sa->sin_port));
        memcpy(response->SourceAddress + 4, &sa->sin_addr, sizeof(sa->sin_addr));
        response->SourceAddressLen = nameLen;
    }
}

/**
 *  @brief Expose the POSIX sendmsg method to the STM32.
 *
 *  The iov buffers from the NuttX msghdr are coalesced into a single contiguous
 *  buffer by the STM32 before transmission.  On the ESP32 side the buffer is
 *  passed to sendmsg as a single iovec element so that ancillary control data
 *  and the destination address are forwarded faithfully.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the sendmsg method.
 */
void WiFiRequestHandler::SendMsg(void * const vpMessage)
{
    TRACE_MESSAGE("SendMsg: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("SendMsg: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("SendMsg: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("SendMsg: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::SendMsgRequest *request = Encoders::ExtractSendMsgRequest(message->Payload, message->PayloadLength, &malformed);

            if (request)
            {
                int32_t mappedFlags = 0;
                response.ResponseErrno = 0;
                response.Result = Mapping::GetEspFlagValue(Mapping::MessageFlags, request->Flags, &mappedFlags);
                if (response.Result == 0)
                {
                    struct sockaddr_in sa = {};
                    struct sockaddr *psa = NULL;
                    socklen_t lenSa = 0;

                    const int nameErrno = MapMsgNameToSockAddr(request->Name, request->NameLength, &sa, &psa, &lenSa);
                    if (nameErrno != 0)
                    {
                        //
                        //  A destination name was supplied but could not be decoded into a
                        //  usable AF_INET address.  Sending anyway would either fail with a
                        //  confusing errno (unconnected socket) or silently reach whatever
                        //  peer the socket happens to already be connected to (connected
                        //  socket).
                        //
                        response.Result = -1;
                        response.ResponseErrno = Mapping::NuttxErrno(nameErrno);
                    }
                    else
                    {
                        struct iovec iov = {};
                        iov.iov_base = request->Buffer;
                        iov.iov_len = request->BufferLength;

                        struct msghdr mhdr = {};
                        mhdr.msg_name = psa;
                        mhdr.msg_namelen = lenSa;
                        mhdr.msg_iov = &iov;
                        mhdr.msg_iovlen = 1;
                        mhdr.msg_control = request->Control;
                        mhdr.msg_controllen = request->ControlLength;
                        mhdr.msg_flags = 0;

                        TRACE_MESSAGE("SendMsg: socket %" PRIi32 ", buffer length %" PRIu32 ", control length %" PRIu32, request->SocketHandle, request->BufferLength, request->ControlLength);

                        int descriptor = -1;
                        if (FindSocket(request->SocketHandle, &descriptor))
                        {
                            response.Result = sendmsg(descriptor, &mhdr, mappedFlags);
                        }
                        else
                        {
                            response.Result = -1;
                            errno = EBADF;
                        }
                        if (response.Result < 0)
                        {
                            response.ResponseErrno = Mapping::NuttxErrno(errno);
                        }
                    }
                }
                else
                {
                    response.ResponseErrno = Mapping::NuttxErrno(EINVAL);
                }

                TRACE_MESSAGE("SendMsg: Result: %" PRIi32 ", errno: %" PRIi32 " - %s", response.Result, response.ResponseErrno, strerror(response.ResponseErrno));

                Encoders::FreeSendMsgRequest(&request);
            }
            else
            {
                if (malformed)
                {
                    ERROR_MESSAGE("SendMsg: the request declares more data than its %" PRIu32 " byte payload holds.", message->PayloadLength);
                    result = StatusCodes::InvalidRequest;
                }
                else
                {
                    result = StatusCodes::EspOutOfMemory;
                }
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }
    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("SendMsg: Exit");
}

/**
 *  @brief Expose the POSIX recvmsg method to the STM32.
 *
 *  Receives a message from the socket and returns the data, source address,
 *  ancillary control data, and output flags to the STM32 in a RecvMsgResponse.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the recvmsg method.
 */
void WiFiRequestHandler::RecvMsg(void * const vpMessage)
{
    TRACE_MESSAGE("RecvMsg: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("RecvMsg: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("RecvMsg: Exit");
        return;
    }

    Esp32Messaging::RecvMsgResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("RecvMsg: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::RecvMsgRequest *request = Encoders::ExtractRecvMsgRequest(message->Payload, message->PayloadLength, &malformed);

            if (request)
            {
                if ((request->Length < 0) || (static_cast<uint64_t>(request->Length) + request->ControlLength > Message::MAXIMUM_PAYLOAD_LENGTH))
                {
                    ERROR_MESSAGE("RecvMsg: requested length %" PRIi32 " plus control length %" PRIu32 " is out of range.", request->Length, request->ControlLength);
                    result = StatusCodes::InvalidRequest;
                }
                else
                {
                    int32_t mappedFlags = 0;
                    response.Result = Mapping::GetEspFlagValue(Mapping::MessageFlags, request->Flags, &mappedFlags);
                    if (response.Result == 0)
                    {
                        response.Buffer = static_cast<uint8_t *>(pvPortMalloc(request->Length));
                        if (response.Buffer == nullptr)
                        {
                            response.Result = -1;
                            response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
                        }
                        else
                        {
                            uint8_t *controlBuf = nullptr;
                            if (request->ControlLength > 0)
                            {
                                controlBuf = static_cast<uint8_t *>(pvPortMalloc(request->ControlLength));
                            }

                            struct sockaddr_in sa = {};
                            struct iovec iov = {};
                            iov.iov_base = response.Buffer;
                            iov.iov_len = request->Length;

                            struct msghdr mhdr = {};
                            if (request->GetSourceAddress != 0)
                            {
                                memset(&sa, 0, sizeof(sa));
                                mhdr.msg_name = &sa;
                                mhdr.msg_namelen = sizeof(sa);
                            }
                            mhdr.msg_iov = &iov;
                            mhdr.msg_iovlen = 1;
                            mhdr.msg_control = controlBuf;
                            mhdr.msg_controllen = (controlBuf != nullptr) ? request->ControlLength : 0;
                            mhdr.msg_flags = 0;

                            TRACE_MESSAGE("RecvMsg: Requesting %" PRIi32 " bytes from socket handle %" PRIi32 ", control buffer %" PRIu32, request->Length, request->SocketHandle, request->ControlLength);

                            int descriptor = -1;
                            if (FindSocket(request->SocketHandle, &descriptor))
                            {
                                response.Result = recvmsg(descriptor, &mhdr, mappedFlags);
                            }
                            else
                            {
                                response.Result = -1;
                                errno = EBADF;
                            }

                            if (response.Result < 0)
                            {
                                response.ResponseErrno = Mapping::NuttxErrno(errno);
                                response.BufferLength = 0;
                                response.SourceAddress = nullptr;
                                response.SourceAddressLength = 0;
                                response.SourceAddressLen = 0;
                                response.Control = nullptr;
                                response.ControlLength = 0;
                                response.MsgFlags = 0;
                            }
                            else
                            {
                                response.BufferLength = response.Result;
                                Mapping::GetStmFlagValue(Mapping::MessageFlags, mhdr.msg_flags, &response.MsgFlags);

                                if ((request->GetSourceAddress != 0) && (mhdr.msg_namelen > 0))
                                {
                                    EncodeSourceAddressToResponse(&sa, mhdr.msg_namelen, &response);
                                }
                                else
                                {
                                    response.SourceAddress = nullptr;
                                    response.SourceAddressLength = 0;
                                    response.SourceAddressLen = 0;
                                }

                                if ((controlBuf != nullptr) && (mhdr.msg_controllen > 0))
                                {
                                    response.ControlLength = mhdr.msg_controllen;
                                    response.Control = controlBuf;
                                    controlBuf = nullptr;
                                }
                                else
                                {
                                    response.ControlLength = 0;
                                    response.Control = nullptr;
                                }
                            }

                            if (controlBuf != nullptr)
                            {
                                vPortFree(controlBuf);
                            }
                        }
                    }
                    else
                    {
                        response.ResponseErrno = Mapping::NuttxErrno(EINVAL);
                    }

                    TRACE_MESSAGE("RecvMsg: Result: %" PRIi32 ", errno: %" PRIi32 " - %s, msg_flags: 0x%" PRIx32, response.Result, response.ResponseErrno, strerror(response.ResponseErrno), response.MsgFlags);
                }

                vPortFree(request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
            response.Buffer = nullptr;
            response.BufferLength = 0;
            response.SourceAddress = nullptr;
            response.SourceAddressLength = 0;
            response.SourceAddressLen = 0;
            response.Control = nullptr;
            response.ControlLength = 0;
            response.MsgFlags = 0;
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedRecvMsgResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeRecvMsgResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    if (response.Buffer)
    {
        vPortFree(response.Buffer);
    }
    if (response.SourceAddress)
    {
        vPortFree(response.SourceAddress);
    }
    if (response.Control)
    {
        vPortFree(response.Control);
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("RecvMsg: Exit");
}

/**
 * @brief Bind a socket to an address.
 *
 * @param request Request from the STM32.
 * @param response Response to the STM32.
 * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
 *         StatusCodes::EspOutOfMemory if memory allocation fails.
 */
StatusCodes::StatusCodes WiFiRequestHandler::Bind(const Esp32Messaging::BindRequest *request, Esp32Messaging::IntegerAndErrnoResponse &response)
{
    if (request->AddrLength == 0)
    {
        //
        //  request->Addr is nullptr when AddrLength is 0, and ExtractSockAddr dereferences
        //  it immediately, so this has to be checked before calling it.
        //
        response.Result = -1;
        response.ResponseErrno = Mapping::NuttxErrno(EFAULT);
        return (StatusCodes::CompletedOk);
    }

    bool addressMalformed = false;
    Esp32Messaging::SockAddr *socketAddress = Encoders::ExtractSockAddr(request->Addr, request->AddrLength, &addressMalformed);
    if (socketAddress == nullptr)
    {
        response.Result = -1;
        response.ResponseErrno = Mapping::NuttxErrno(addressMalformed ? EINVAL : ENOMEM);
        return (addressMalformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory);
    }

    struct sockaddr_in sa = {};
    int32_t family = 0;
    errno = 0;
    if ((Mapping::GetEspValue(Mapping::AddressFamily, socketAddress->Family, &family) == 0) && (family == AF_INET))
    {
        sa.sin_family = socketAddress->Family;
        sa.sin_port = socketAddress->Port;
        memcpy(&sa.sin_addr, &socketAddress->Ip4Address, sizeof(socketAddress->Ip4Address));
        TRACE_MESSAGE("Bind: Socket handle: %" PRIi32, request->SocketHandle);
        TRACE_MESSAGE("Bind: Family: %" PRIi32, static_cast<int32_t>(sa.sin_family));
        TRACE_MESSAGE("Bind: IP address: %s", Utils::Ipv4AddressToString(sa.sin_addr.s_addr).c_str());
        TRACE_MESSAGE("Bind: Port: %" PRIu16, ntohs(sa.sin_port));
        int descriptor = -1;
        if (FindSocket(request->SocketHandle, &descriptor))
        {
            response.Result = bind(descriptor, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
        }
        else
        {
            response.Result = -1;
            errno = EBADF;
        }
        if (response.Result != 0)
        {
            response.ResponseErrno = Mapping::NuttxErrno(errno);
        }
    }
    else
    {
        response.Result = -1;
        response.ResponseErrno = Mapping::NuttxErrno(EAFNOSUPPORT);
    }

    TRACE_MESSAGE("Bind: Error code: %" PRIi32 " - %s", static_cast<int32_t>(errno), strerror(errno));
    Utils::DeleteAndNullifyPointer(socketAddress);

    return (StatusCodes::CompletedOk);
}

/**
 *  @brief Expose the POSIX bind method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the bind method.
 */
void WiFiRequestHandler::Bind(void * const vpMessage)
{
    TRACE_MESSAGE("Bind: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Bind: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Bind: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Bind: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::BindRequest *request = Encoders::ExtractBindRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                result = Bind(request, response);
                Encoders::FreeBindRequest(&request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();
    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Bind: Exit");
}

/**
 *  @brief Expose the POSIX listen method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the listen method.
 */
void WiFiRequestHandler::Listen(void * const vpMessage)
{
    TRACE_MESSAGE("Listen: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Listen: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Listen: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Listen: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::ListenRequest *request = Encoders::ExtractListenRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                int descriptor = -1;
                if (FindSocket(request->SocketHandle, &descriptor))
                {
                    response.Result = listen(descriptor, request->BackLog);
                }
                else
                {
                    response.Result = -1;
                    errno = EBADF;
                }
                response.ResponseErrno = (response.Result == 0) ? 0 : Mapping::NuttxErrno(errno);
                Utils::DeleteAndNullifyPointer(request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }

    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Listen: Exit");
}

/**
 *  @brief Expose the POSIX shutdown method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the shutdown method.
 */
void WiFiRequestHandler::Shutdown(void * const vpMessage)
{
    TRACE_MESSAGE("Shutdown: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Shutdown: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Shutdown: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Shutdown: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::ShutdownRequest *request = Encoders::ExtractShutdownRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                int descriptor = -1;
                if (FindSocket(request->SocketHandle, &descriptor))
                {
                    //
                    //  NuttX numbers how 1 (SHUT_RD), 2 (SHUT_WR) and 3 (SHUT_RDWR) while lwIP uses
                    //  0, 1 and 2, so the STM32 value is translated here, as errno values are.
                    //
                    if ((request->How >= 1) && (request->How <= 3))
                    {
                        response.Result = shutdown(descriptor, request->How - 1);
                    }
                    else
                    {
                        response.Result = -1;
                        errno = EINVAL;
                    }
                }
                else
                {
                    response.Result = -1;
                    errno = EBADF;
                }
                response.ResponseErrno = (response.Result == 0) ? 0 : Mapping::NuttxErrno(errno);
                Utils::DeleteAndNullifyPointer(request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }

    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Shutdown: Exit");
}

/**
 * @brief Process the accept request from the STM32.
 *
 * @param request Request from the STM32.
 * @param response Response to the STM32.
 *
 * @return StatusCodes::StatusCodes Returns StatusCodes::CompletedOk if the operation succeeds,
 *         StatusCodes::EspOutOfMemory if memory allocation fails.
 */
StatusCodes::StatusCodes WiFiRequestHandler::Accept(const Esp32Messaging::AcceptRequest *request, Esp32Messaging::AcceptResponse &response)
{
    struct sockaddr sa = {};
    socklen_t saLen = sizeof(sa);
    int descriptor = -1;
    if (FindSocket(request->SocketHandle, &descriptor))
    {
        response.Result = accept(descriptor, &sa, &saLen);
    }
    else
    {
        response.Result = -1;
        errno = EBADF;
    }
    if (response.Result >= 0)
    {
        response.Result = RegisterSocket(response.Result);
        auto *sockAddr = static_cast<Esp32Messaging::SockAddr *>(pvPortMalloc(sizeof(Esp32Messaging::SockAddr)));
        if (sockAddr)
        {
            memset(sockAddr, 0, sizeof(Esp32Messaging::SockAddr));
            Mapping::GetStmValue(Mapping::AddressFamily, sa.sa_family, reinterpret_cast<int8_t *>(&sockAddr->Family));
            auto *sin = reinterpret_cast<struct sockaddr_in *>(&sa);
            sockAddr->Port = sin->sin_port;
            memcpy(&sockAddr->Ip4Address, &sin->sin_addr, sizeof(sin->sin_addr));
            response.AddrLength = Encoders::EncodedSockAddrBufferSize(sockAddr);
            response.Addr = static_cast<uint8_t *>(pvPortMalloc(response.AddrLength));
            if (response.Addr == nullptr)
            {
                Utils::DeleteAndNullifyPointer(sockAddr);
                return (StatusCodes::EspOutOfMemory);
            }
            Encoders::EncodeSockAddr(sockAddr, response.Addr);
            Utils::DeleteAndNullifyPointer(sockAddr);
            response.ResponseErrno = 0;
            TRACE_MESSAGE("Accept: Socket handle: %ld", response.Result);
            TRACE_MESSAGE("Accept: Family: %d", sin->sin_family);
            TRACE_MESSAGE("Accept: IP address: %s", Utils::Ipv4AddressToString(sin->sin_addr.s_addr).c_str());
            TRACE_MESSAGE("Accept: Port: %d", ntohs(sin->sin_port));
        }
        else
        {
            return (StatusCodes::EspOutOfMemory);
        }
    }
    else
    {
        response.AddrLength = 0;
        response.Addr = nullptr;
        response.ResponseErrno = Mapping::NuttxErrno(errno);
    }
    return (StatusCodes::CompletedOk);
}

/**
 *  @brief Expose the POSIX accept method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the accept method.
 */
void WiFiRequestHandler::Accept(void * const vpMessage)
{
    TRACE_MESSAGE("Accept: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Accept: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Accept: Exit");
        return;
    }

    Esp32Messaging::AcceptResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Accept: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::AcceptRequest *request = Encoders::ExtractAcceptRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                result = Accept(request, response);
                Utils::DeleteAndNullifyPointer(request);
            }
            else
            {
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedAcceptResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeAcceptResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    Utils::DeleteAndNullifyPointer(response.Addr);
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Accept: Exit");
}

/**
 *  @brief Expose the simulation of the POSIX ioctl method to the STM32.
 *
 *  This is a simulation of the ioctl method as this is not supported by the
 *  ESP-IDF framework.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the ioctl method.
 */
void WiFiRequestHandler::Ioctl(void * const vpMessage)
{
    TRACE_MESSAGE("Ioctl: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Ioctl: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Ioctl: Exit");
        return;
    }

    Esp32Messaging::IoctlResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Ioctl: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::IoctlRequest *request = Encoders::ExtractIoctlRequest(message->Payload, message->PayloadLength, &malformed);
            if (request == nullptr)
            {
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(malformed ? EINVAL : ENOMEM);
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }
            else
            {
                esp_netif_ip_info_t ipInfo;
                Esp32Messaging::SockAddr sa = {};

                Mapping::GetStmValue(Mapping::AddressFamily, AF_INET, reinterpret_cast<int8_t *>(&sa.Family));
                response.AddrLength = 0;
                response.Addr = nullptr;

                switch (request->Command)
                {
                    case SIOCGIFNETMASK: /* Get network mask */
                        if (esp_netif_get_ip_info(_stationNetIfHandle, &ipInfo) == ESP_OK)
                        {
                            memcpy(&sa.Ip4Address, &ipInfo.netmask, sizeof(ipInfo.netmask));
                            response.AddrLength = Encoders::EncodedSockAddrBufferSize(&sa);
                            response.Addr = static_cast<uint8_t *>(pvPortMalloc(response.AddrLength));
                            if (response.Addr == nullptr)
                            {
                                response.Result = -1;
                                response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
                                result = StatusCodes::EspOutOfMemory;
                            }
                            else
                            {
                                Encoders::EncodeSockAddr(&sa, response.Addr);
                            }
                        }
                        else
                        {
                            response.Result = -1;
                            response.ResponseErrno = Mapping::NuttxErrno(EIO);
                        }
                        break;
                    case SIOCGIFHWADDR: /* Get hardware address */
                        response.AddrLength = 6;
                        response.Addr = static_cast<uint8_t *>(pvPortMalloc(6));
                        if (response.Addr == nullptr)
                        {
                            response.Result = -1;
                            response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
                            result = StatusCodes::EspOutOfMemory;
                        }
                        else
                        {
                            GetMacAddress(response.Addr, WIFI_IF_STA);
                        }
                        break;
                    case SIOCGIFADDR: /* Get IP address */
                    case SIOCGIFCONF: /* Return an interface list (IPv4) */
                        if (esp_netif_get_ip_info(_stationNetIfHandle, &ipInfo) == ESP_OK)
                        {
                            memcpy(&sa.Ip4Address, &ipInfo.ip, sizeof(ipInfo.ip));
                            response.AddrLength = Encoders::EncodedSockAddrBufferSize(&sa);
                            response.Addr = static_cast<uint8_t *>(pvPortMalloc(response.AddrLength));
                            if (response.Addr == nullptr)
                            {
                                response.Result = -1;
                                response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
                                result = StatusCodes::EspOutOfMemory;
                            }
                            else
                            {
                                Encoders::EncodeSockAddr(&sa, response.Addr);
                            }
                        }
                        else
                        {
                            response.Result = -1;
                            response.ResponseErrno = Mapping::NuttxErrno(EIO);
                        }
                        break;
                    case SIOCGIFFLAGS: /* Gets the interface flags */
                        if (esp_netif_get_ip_info(_stationNetIfHandle, &ipInfo) == ESP_OK)
                        {
                            response.Flags = IFF_UP;
                        }
                        else
                        {
                            response.Flags = IFF_DOWN;
                        }
                        break;
                    case SIOCSESPNONBLOCK: /* Set or clear O_NONBLOCK on the lwip socket */
                        //
                        //  The generated IoctlRequest only carries Command, so the extras are read from the
                        //  payload, after checking that they are there.  SocketHandle is the lwip fd
                        //  (as setsockopt uses); lwip_fcntl honours only O_NONBLOCK on F_SETFL.
                        //
                        if (message->PayloadLength < (3 * sizeof(int32_t)))
                        {
                            response.Result = -1;
                            response.ResponseErrno = Mapping::NuttxErrno(EINVAL);
                            result = StatusCodes::InvalidRequest;
                        }
                        else
                        {
                            const int socketHandle = static_cast<int>(Encoders::ExtractInt32(message->Payload + sizeof(int32_t)));
                            const int nonBlocking = static_cast<int>(Encoders::ExtractInt32(message->Payload + (2 * sizeof(int32_t))));
                            int flags = lwip_fcntl(socketHandle, F_GETFL, 0);
                            if (flags < 0)
                            {
                                response.Result = -1;
                                response.ResponseErrno = Mapping::NuttxErrno(errno);
                            }
                            else
                            {
                                if (nonBlocking != 0)
                                {
                                    flags |= O_NONBLOCK;
                                }
                                else
                                {
                                    flags &= ~O_NONBLOCK;
                                }
                                response.Result = lwip_fcntl(socketHandle, F_SETFL, flags);
                                if (response.Result != 0)
                                {
                                    response.ResponseErrno = Mapping::NuttxErrno(errno);
                                }
                            }
                            TRACE_MESSAGE("Ioctl SIOCSESPNONBLOCK: socket %d nonblock=%d result=%ld", socketHandle, nonBlocking, static_cast<long>(response.Result));
                        }
                        break;
                    default:
                        response.Result = -1;
                        response.ResponseErrno = Mapping::NuttxErrno(EINVAL);
                        TRACE_MESSAGE("Unknown ioctl request %04" PRIx32, static_cast<uint32_t>(request->Command));
                        break;
                }
                Utils::DeleteAndNullifyPointer(request);
            }
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();
    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIoctlResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIoctlResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    Utils::DeleteAndNullifyPointer(response.Addr);
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Ioctl: Exit");
}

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
StatusCodes::StatusCodes WiFiRequestHandler::GetSockPeerName(const Esp32Messaging::GetSockPeerNameRequest * const request, const WiFiFunction::WiFiFunction methodToCall, Esp32Messaging::GetSockPeerNameResponse &response)
{
    struct sockaddr sa = {};
    socklen_t saLen = sizeof(sa);
    int descriptor = -1;
    if (!FindSocket(request->SocketHandle, &descriptor))
    {
        response.Result = -1;
        errno = EBADF;
    }
    else
    {
        if (methodToCall == WiFiFunction::GetSockName)
        {
            response.Result = getsockname(descriptor, &sa, &saLen);
        }
        else
        {
            response.Result = getpeername(descriptor, &sa, &saLen);
        }
    }
    if (response.Result == 0)
    {
        auto *sockAddr = static_cast<Esp32Messaging::SockAddr *>(pvPortMalloc(sizeof(Esp32Messaging::SockAddr)));
        if (sockAddr == nullptr)
        {
            response.AddrLength = 0;
            response.Addr = nullptr;
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
            return (StatusCodes::EspOutOfMemory);
        }
        memset(sockAddr, 0, sizeof(Esp32Messaging::SockAddr));
        Mapping::GetStmValue(Mapping::AddressFamily, sa.sa_family, reinterpret_cast<int8_t *>(&sockAddr->Family));
        auto *sin = reinterpret_cast<struct sockaddr_in *>(&sa);
        sockAddr->Port = sin->sin_port;
        memcpy(&sockAddr->Ip4Address, &sin->sin_addr, sizeof(sin->sin_addr));
        response.AddrLength = Encoders::EncodedSockAddrBufferSize(sockAddr);
        response.Addr = static_cast<uint8_t *>(pvPortMalloc(response.AddrLength));
        if (response.Addr == nullptr)
        {
            Utils::DeleteAndNullifyPointer(sockAddr);
            response.AddrLength = 0;
            response.Addr = nullptr;
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENOMEM);
            return (StatusCodes::EspOutOfMemory);
        }
        Encoders::EncodeSockAddr(sockAddr, response.Addr);
        Utils::DeleteAndNullifyPointer(sockAddr);
        response.ResponseErrno = 0;
        TRACE_MESSAGE("GetSockPeerName: Socket handle: %" PRIi32, request->SocketHandle);
        TRACE_MESSAGE("GetSockPeerName: Family: %" PRIi32, static_cast<int32_t>(sin->sin_family));
        TRACE_MESSAGE("GetSockPeerName: IP address: %s", Utils::Ipv4AddressToString(sin->sin_addr.s_addr).c_str());
        TRACE_MESSAGE("GetSockPeerName: Port: %" PRIi32, static_cast<int32_t>(ntohs(sin->sin_port)));
    }
    else
    {
        response.AddrLength = 0;
        response.Addr = nullptr;
        response.ResponseErrno = Mapping::NuttxErrno(errno);
        ERROR_MESSAGE("Failure: Result code %" PRIi32 " (%s), errno %" PRIi32 " (%s)", response.Result, esp_err_to_name(response.Result), static_cast<int32_t>(errno), strerror(errno));
    }
    return StatusCodes::CompletedOk;
}

/**
 *  @brief Expose the POSIX getsockname method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the getsockname method.
 *
 *  @param methodToCall
 *      Which method should be called, getsockname or getpeername?
 */
void WiFiRequestHandler::GetSockPeerName(void * const vpMessage, const WiFiFunction::WiFiFunction methodToCall)
{
    TRACE_MESSAGE("GetSockPeerName: Enter");

    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("GetSockPeerName: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("GetSockPeerName: Exit");
        return;
    }

    Esp32Messaging::GetSockPeerNameResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("GetSockPeerName: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        if (IsConnected())
        {
            bool malformed = false;
            Esp32Messaging::GetSockPeerNameRequest *request = Encoders::ExtractGetSockPeerNameRequest(message->Payload, message->PayloadLength, &malformed);
            if (request)
            {
                result = GetSockPeerName(request, methodToCall, response);
            }
            else
            {
                response.Result = -1;
                response.ResponseErrno = Mapping::NuttxErrno(malformed ? EINVAL : ENOMEM);
                result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
            }

            Utils::DeleteAndNullifyPointer(request);
        }
        else
        {
            response.Result = -1;
            response.ResponseErrno = Mapping::NuttxErrno(ENETDOWN);
        }
    }

    message->DeletePayload();
    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedGetSockPeerNameResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeGetSockPeerNameResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    Utils::DeleteAndNullifyPointer(response.Addr);
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("GetSockPeerName: Exit");
}

/**
 *  @brief Expose the POSIX getsockname method to the STM32.
 *
 *  @param message
 *      Message structure containing the parameters for the getsockname method.
 */
void WiFiRequestHandler::GetSockName(void * const vpMessage)
{
    TRACE_MESSAGE("GetSockName: Enter");
    GetSockPeerName(vpMessage, WiFiFunction::GetSockName);
    TRACE_MESSAGE("GetSockName: Exit");
}

/**
 *  @brief Expose the POSIX getpeername method to the STM32.
 *
 *  @param message
 *      Message structure containing the parameters for the getpeername method.
 */
void WiFiRequestHandler::GetPeerName(void * const vpMessage)
{
    TRACE_MESSAGE("GetPeerName: Enter");
    GetSockPeerName(vpMessage, WiFiFunction::GetPeerName);
    TRACE_MESSAGE("GetPeerName: Exit");
}

/**
 *  @brief Lock the _pollRequests object.
 */
void WiFiRequestHandler::LockPollRequests()
{
    xSemaphoreTake(_pollRequestListMutex, portMAX_DELAY);
}

/**
 *  @brief Unlock the _pollRequests object.
 */
void WiFiRequestHandler::UnlockPollRequests()
{
    xSemaphoreGive(_pollRequestListMutex);
}

/**
 *  @brief Record a socket this handler created and return the handle the STM32 should use for it.
 *
 *  Today the handle is the lwIP descriptor itself.  This is the one place that decides
 *  what the STM32 is given, so mapping handles the STM32 creates onto lwIP descriptors
 *  only changes this function, FindSocket() and ReleaseSocket().
 *
 *  @param descriptor
 *      lwIP descriptor returned by socket() or accept().
 *
 *  @returns
 *      Handle to send to the STM32.
 */
int32_t WiFiRequestHandler::RegisterSocket(const int descriptor)
{
    const auto handle = static_cast<int32_t>(descriptor);
    xSemaphoreTake(_socketHandlesMutex, portMAX_DELAY);
    _socketHandles[handle] = descriptor;
    xSemaphoreGive(_socketHandlesMutex);
    return (handle);
}

/**
 *  @brief Find the lwIP descriptor behind a socket handle from the STM32.
 *
 *  Only handles given out by RegisterSocket() and not yet released are found.  Anything
 *  else could be a descriptor belonging to another part of the firmware, such as an open
 *  LittleFS file or a poll request's dummy socket, and must not be read, written or closed
 *  on the STM32's behalf.
 *
 *  @param handle
 *      Socket handle carried by the STM32's request.
 *
 *  @param descriptor
 *      Set to the lwIP descriptor when the handle is found.
 *
 *  @returns
 *      true if the handle is one this handler issued, false otherwise.
 */
bool WiFiRequestHandler::FindSocket(const int32_t handle, int * const descriptor)
{
    xSemaphoreTake(_socketHandlesMutex, portMAX_DELAY);
    const auto entry = _socketHandles.find(handle);
    const bool found = (entry != _socketHandles.end());
    if (found)
    {
        *descriptor = entry->second;
    }
    xSemaphoreGive(_socketHandlesMutex);
    if (!found)
    {
        ERROR_MESSAGE("Socket handle %" PRIi32 " was not issued by this handler, refusing it.", handle);
    }
    return (found);
}

/**
 *  @brief Forget a socket handle once the socket behind it has been closed.
 *
 *  @param handle
 *      Socket handle carried by the STM32's close request.
 */
void WiFiRequestHandler::ReleaseSocket(const int32_t handle)
{
    xSemaphoreTake(_socketHandlesMutex, portMAX_DELAY);
    _socketHandles.erase(handle);
    xSemaphoreGive(_socketHandlesMutex);
}

/**
 *  @brief Open the socket a poll request is woken up with.
 *
 *  A poll() on the caller's socket also waits on this one, so a datagram sent to it ends the poll early.
 *  It is bound to the loopback address and connected to its own address, so the datagram sent with
 *  send() goes to the socket itself and makes it readable.  An unconnected socket had no destination,
 *  and nothing written to it ever reached the poll (issue #239).
 *
 *  The address family does not have to match anything, so no DNS lookup is needed to create it
 *  (issue #282) - a getaddrinfo failure was previously misread as success (>= 0 is always true for it)
 *  and could dereference a null addrinfo.
 *
 *  @returns
 *      Handle to the socket that has just been opened or -1 if there is a problem.
 */
int WiFiRequestHandler::OpenWakeSocket()
{
    TRACE_MESSAGE("OpenWakeSocket: Enter");

    int wakeSocket = socket(AF_INET, SOCK_DGRAM, 0);
    if (wakeSocket >= 0)
    {
        struct sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_len = sizeof(address);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        socklen_t length = sizeof(address);
        if ((bind(wakeSocket, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) < 0) || (getsockname(wakeSocket, reinterpret_cast<struct sockaddr *>(&address), &length) < 0) || (connect(wakeSocket, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) < 0))
        {
            const int savedErrno = errno;
            close(wakeSocket);
            errno = savedErrno;
            wakeSocket = -1;
        }
    }

    TRACE_MESSAGE("OpenWakeSocket: Exit, result %d", wakeSocket);

    return (wakeSocket);
}

/**
 *  @brief Close the socket of an active poll request and release the request.
 *
 *  Whoever releases a request is the only one that closes its socket, and nothing releases a request
 *  that a task is still blocked in poll() on (issue #395).
 *
 *  @param activePoll
 *      Request to release, taken by reference so the caller's pointer is nullified.
 */
void WiFiRequestHandler::ReleaseActivePoll(ActivePoll *&activePoll)
{
    if (activePoll != nullptr)
    {
        if (activePoll->Descriptors[POLL_DUMMY_FD_INDEX].fd >= 0)
        {
            close(activePoll->Descriptors[POLL_DUMMY_FD_INDEX].fd);
        }
        if (activePoll->Finished != nullptr)
        {
            vSemaphoreDelete(activePoll->Finished);
        }
        Utils::DeleteAndNullifyPointer(activePoll);
    }
}

/**
 *  @brief Debug method to dump all of the active poll requests.
 */
void WiFiRequestHandler::DumpActivePollRequests()
{
    TRACE_MESSAGE("DumpActivePollRequests: Enter");
    LockPollRequests();
    auto it = _pollRequests.begin();
    while (it != _pollRequests.end())
    {
        //
        //  fds is marked as unused as in debug mode the TRACE_MESSAGE results in the usage being thrown away.
        //  Basically, we are trying to keep the compiler happy and not generate misleading warnings.
        //
        // cppcheck-suppress unreadVariable symbolName=fds
        __attribute__((unused)) struct pollfd *fds = it->second->Descriptors;
        TRACE_MESSAGE("DumpActiveRequests: Key %08x, socket %d, dummy socket %d", static_cast<uint>(it->first), fds[POLL_FD_INDEX].fd, fds[POLL_DUMMY_FD_INDEX].fd);
        it++;
    }
    UnlockPollRequests();
    TRACE_MESSAGE("DumpActivePollRequests: Exit");
}

/**
 *  @brief Make a poll request, with its wake socket, and add it to the active requests.
 *
 *  @param descriptor
 *      The socket to poll.
 *
 *  @param events
 *      The ESP-IDF events to poll for.
 *
 *  @param requestId
 *      Message ID of the setup request, which names the request.
 *
 *  @param timeoutMs
 *      How long to poll, in milliseconds.  Zero or less polls until the socket has an event.
 *
 *  @returns
 *      The request, nullptr with errno set if it could not be made or there is already one with this ID.
 */
WiFiRequestHandler::ActivePoll *WiFiRequestHandler::CreateActivePoll(const int descriptor, const int32_t events, const uint32_t requestId, const int32_t timeoutMs)
{
    auto *activePoll = static_cast<ActivePoll *>(pvPortMalloc(sizeof(ActivePoll)));
    if (activePoll == nullptr)
    {
        errno = ENOMEM;
        return (nullptr);
    }
    memset(activePoll, 0, sizeof(ActivePoll));
    activePoll->Descriptors[POLL_DUMMY_FD_INDEX].fd = -1;
    activePoll->Finished = xSemaphoreCreateBinary();
    if (activePoll->Finished == nullptr)
    {
        ReleaseActivePoll(activePoll);
        errno = ENOMEM;
        return (nullptr);
    }

    const int wakeSocket = OpenWakeSocket();
    if (wakeSocket < 0)
    {
        const int savedErrno = errno;
        ReleaseActivePoll(activePoll);
        errno = savedErrno;
        return (nullptr);
    }

    activePoll->RequestId = requestId;
    activePoll->TimeoutMs = (timeoutMs > 0) ? timeoutMs : -1;
    activePoll->Descriptors[POLL_FD_INDEX].fd = descriptor;
    activePoll->Descriptors[POLL_FD_INDEX].events = static_cast<short>(static_cast<uint16_t>(static_cast<uint32_t>(events) & 0xffffU));
    activePoll->Descriptors[POLL_DUMMY_FD_INDEX].fd = wakeSocket;
    activePoll->Descriptors[POLL_DUMMY_FD_INDEX].events = POLLIN;

    LockPollRequests();
    const bool inserted = _pollRequests.insert({requestId, activePoll}).second;
    UnlockPollRequests();

    if (!inserted)
    {
        TRACE_MESSAGE("CreateActivePoll: Duplicate setup message ID 0x%08x, rejecting", static_cast<uint>(requestId));
        ReleaseActivePoll(activePoll);
        errno = EEXIST;
    }
    return (activePoll);
}

/**
 *  @brief Setup a poll request an assign it to a thread in the thread pool.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the poll method.
 *
 *  @returns
 *      0 if a worker has been given the request.  -1 with errno set if not, ENOBUFS when the thread pool
 *      has no worker free, as for the other socket calls (issue #696).
 */
int WiFiRequestHandler::PollSetup(void * const vpMessage)
{
    TRACE_MESSAGE("PollSetup: Enter");

    int result = 0;
    if (vpMessage == nullptr)
    {
        errno = EINVAL;
        return (-1);
    }
    auto * const request = static_cast<Esp32Messaging::PollRequest *>(vpMessage);
    int descriptor = -1;
    if (!FindSocket(request->SocketHandle, &descriptor))
    {
        errno = EBADF;
        return (-1);
    }

    int32_t events;
    Mapping::GetEspFlagValue(Mapping::PollEvents, request->Events, &events);
    TRACE_MESSAGE("Poll: Requested Nuttx events 0x%04x maps to ESP events 0x%04x", request->Events, static_cast<uint>(events));

    ActivePoll *activePoll = CreateActivePoll(descriptor, events, request->SetupMessageId, request->Timeout);
    if (activePoll == nullptr)
    {
        return (-1);
    }

#ifdef WIFI_DEBUG
    DumpActivePollRequests();
#endif

    try
    {
        SystemRequestHandler::SharedThreadPool()->Execute(PollSocket, reinterpret_cast<void *>(activePoll));
    }
    catch (const ThreadPoolException &)
    {
        //
        //  The pool has no free worker to run PollSocket, so nothing will ever call
        //  PollTeardown for this request.  The entry and the request have to be cleaned up
        //  here instead, mirroring the duplicate-setup-message-ID rejection above.  No
        //  worker has seen the request, so it is released directly.
        //
        TRACE_MESSAGE("PollSetup: Thread pool exhausted, rejecting");
        LockPollRequests();
        _pollRequests.erase(request->SetupMessageId);
        UnlockPollRequests();
        ReleaseActivePoll(activePoll);
        errno = ENOBUFS;
        return (-1);
    }

    TRACE_MESSAGE("PollSetup: Exit, result %d", result);

    return (result);
}

/**
 *  @brief Teardown a poll request that has previously been setup by PollSetup.
 *
 *  The request is claimed under the lock, so the poll worker can no longer complete it, and the worker
 *  is woken through its wake socket.  This then waits for the worker to leave poll() and say that it has
 *  finished with the request, and only then closes the socket and frees the request, so the socket is
 *  closed once and nothing is freed under a poll() that is still using it (issues #239 and #395).
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the poll method.
 *
 *  @returns
 *      0 if the request was torn down or had already completed, -1 if the worker did not stop.
 */
int WiFiRequestHandler::PollTeardown(void * const vpMessage)
{
    TRACE_MESSAGE("PollTeardown: Enter");
    int result = 0;

    auto * const request = static_cast<Esp32Messaging::PollRequest *>(vpMessage);

#ifdef WIFI_DEBUG
    DumpActivePollRequests();
#endif

    ActivePoll *activePoll = nullptr;
    LockPollRequests();
    auto it = _pollRequests.find(request->SetupMessageId);
    if (it != _pollRequests.end())
    {
        TRACE_MESSAGE("PollTeardown: Found socket handle for request 0x%08x", static_cast<uint>(request->SetupMessageId));
        activePoll = it->second;
        activePoll->Cancelled = true;
        _pollRequests.erase(it);
    }
    UnlockPollRequests();

    if (activePoll == nullptr)
    {
        //
        //  We do not treat this as an error as the request completed, and was removed by the worker,
        //  before the teardown arrived.
        //
        TRACE_MESSAGE("PollTeardown: Cannot find request %08x", static_cast<uint>(request->SetupMessageId));
    }
    else
    {
        //
        //  The wake socket is connected to itself, so this makes it readable and ends the poll.  If it fails
        //  the worker is only released by an event on the polled socket, which the wait below allows for.
        //
        if (send(activePoll->Descriptors[POLL_DUMMY_FD_INDEX].fd, "E", 1, 0) < 0)
        {
            ERROR_MESSAGE("PollTeardown: Cannot wake the poll for request 0x%08x, errno %d", static_cast<uint>(request->SetupMessageId), errno);
        }

        xSemaphoreTake(activePoll->Finished, _pollCancelTimeout / portTICK_PERIOD_MS);
        LockPollRequests();
        const bool workerDone = activePoll->WorkerDone;
        if (!workerDone)
        {
            //
            //  The worker is still in poll().  It frees the request itself when it comes out.
            //
            activePoll->Abandoned = true;
        }
        UnlockPollRequests();
        if (workerDone)
        {
            ReleaseActivePoll(activePoll);
        }
        else
        {
            ERROR_MESSAGE("PollTeardown: The poll for request 0x%08x did not stop within the timeout", static_cast<uint>(request->SetupMessageId));
            errno = ETIMEDOUT;
            result = -1;
        }
    }

#ifdef WIFI_DEBUG
    DumpActivePollRequests();
#endif

    TRACE_MESSAGE("PollTeardown: Exit, result %d", result);

    return (result);
}

/**
 *  @brief Execute the actual request to poll a socket.
 *
 *  The worker owns the request until it comes out of poll().  If the request has been torn down in the
 *  meantime the teardown owns it from then on: the worker says it has finished, or frees the request itself
 *  if the teardown gave up waiting, and sends nothing, since the STM32 has already forgotten the request.
 *  Otherwise the worker removes the request, frees it, and reports the result to the STM32.
 *
 *  @param activePollPointer
 *      The request to poll, a pointer to an ActivePoll that PollSetup put in _pollRequests.
 */
void WiFiRequestHandler::PollSocket(void * const activePollPointer)
{
    TRACE_MESSAGE("PollSocket: Enter");

    auto *activePoll = static_cast<ActivePoll *>(activePollPointer);
    Esp32Messaging::InterruptPollResponse response = {};

    LockPollRequests();
    const bool cancelledBeforeStart = activePoll->Cancelled;
    UnlockPollRequests();

    if (!cancelledBeforeStart)
    {
        //
        //  A poll whose time runs out returns 0 with no events, which is reported to the STM32 like any other
        //  result, so the worker is released even if the teardown never arrives.
        //
        response.Result = poll(activePoll->Descriptors, 2, activePoll->TimeoutMs);
        if (response.Result == 0)
        {
            TRACE_MESSAGE("PollSocket: Poll for request 0x%08x timed out after %ld ms", static_cast<uint>(activePoll->RequestId), static_cast<long>(activePoll->TimeoutMs));
        }
        if (response.Result < 0)
        {
            response.ResponseErrno = Mapping::NuttxErrno(errno);
        }
    }

    bool report = false;
    LockPollRequests();
    if (activePoll->Cancelled)
    {
        if (activePoll->Abandoned)
        {
            UnlockPollRequests();
            ReleaseActivePoll(activePoll);
            LockPollRequests();
        }
        else
        {
            activePoll->WorkerDone = true;
            xSemaphoreGive(activePoll->Finished);
        }
    }
    else
    {
        if (response.Result >= 0)
        {
            Mapping::GetStmFlagValue(Mapping::PollEvents, activePoll->Descriptors[POLL_FD_INDEX].revents, reinterpret_cast<int16_t *>(&response.ReturnedEvents));
            if (response.ReturnedEvents != 0)
            {
                response.Result = 1;
            }
            TRACE_MESSAGE("PollSocket: Returned ESP32 events 0x%04x maps to NuttX events 0x%04x", activePoll->Descriptors[POLL_FD_INDEX].revents, response.ReturnedEvents);
        }
        response.SetupMessageId = activePoll->RequestId;
        _pollRequests.erase(activePoll->RequestId);
        report = true;
    }
    UnlockPollRequests();
    if (report)
    {
        ReleaseActivePoll(activePoll);
    }
    TRACE_MESSAGE("PollSocket: Return value from poll: %ld", response.Result);

    if (!report)
    {
        TRACE_MESSAGE("PollSocket: Exit, torn down");
        return;
    }

    auto *message = static_cast<Message *>(pvPortMalloc(sizeof(Message)));
    if (message == nullptr)
    {
        //
        //  There is not a lot we can do here - maybe consider a reset ???
        //
        ERROR_MESSAGE("PollSocket: Failed to allocate memory for message");
        return;
    }
    memset(static_cast<void *>(message), 0, sizeof(Message));
    message->Interface = Esp32Interfaces::WiFi;
    message->Function = WiFiFunction::InterruptPollResponse;
    message->MessageID = _messageDispatcher->GetNextMessageID();
    message->PayloadLength = Encoders::EncodedInterruptPollResponseBufferSize(&response);
    message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
    if (message->Payload == nullptr)
    {
        message->PayloadLength = 0;
        message->StatusCode = StatusCodes::EspOutOfMemory;
    }
    else
    {
        Encoders::EncodeInterruptPollResponse(&response, message->Payload);
        message->StatusCode = StatusCodes::CompletedOk;
    }
    message->MessageType = MessageTypes::Event;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("PollSocket: Exit");
}

/**
 *  @brief Expose the poll method to the STM32.
 *
 *  @param vpMessage
 *      Message structure containing the parameters for the poll method.
 */
void WiFiRequestHandler::Poll(void * const vpMessage)
{
    TRACE_MESSAGE("Poll: Enter");
    auto * const message = static_cast<Message *>(vpMessage);

    if (message == nullptr)
    {
        //
        //  There is no message to attach a status code to and no MessageID to correlate a
        //  response with, so the failure is reported as an event instead of a response.
        //
        ERROR_MESSAGE("Poll: Received a null message; cannot process the request.");
        if (_instance != nullptr)
        {
            WiFiRequestHandler::RaiseErrorEvent(StatusCodes::InvalidRequest, nullptr, 0);
        }
        TRACE_MESSAGE("Poll: Exit");
        return;
    }

    Esp32Messaging::IntegerAndErrnoResponse response = {};
    StatusCodes::StatusCodes result = StatusCodes::CompletedOk;

    if (message->Payload == nullptr)
    {
        ERROR_MESSAGE("Poll: Received a message with a null payload.");
        result = StatusCodes::InvalidRequest;
    }
    else
    {
        bool malformed = false;
        Esp32Messaging::PollRequest *request = Encoders::ExtractPollRequest(message->Payload, message->PayloadLength, &malformed);
        if (request)
        {
            if (request->Setup == 1)
            {
                if (IsConnected())
                {
                    response.Result = PollSetup(static_cast<void *>(request));
                }
                else
                {
                    errno = ENETDOWN;
                    response.Result = -1;
                }
            }
            else
            {
                //
                //  Tearing a poll down does not need a connection.  The STM32 does not repeat a
                //  teardown that was refused, so the poll would keep its worker until it timed out.
                //
                response.Result = PollTeardown(static_cast<void *>(request));
            }

            if (response.Result < 0)
            {
                response.ResponseErrno = Mapping::NuttxErrno(errno);
            }
            Utils::DeleteAndNullifyPointer(request);
        }
        else
        {
            result = malformed ? StatusCodes::InvalidRequest : StatusCodes::EspOutOfMemory;
        }
    }

    message->DeletePayload();

    if (result != StatusCodes::CompletedOk)
    {
        message->StatusCode = result;
    }
    else
    {
        message->PayloadLength = Encoders::EncodedIntegerAndErrnoResponseBufferSize(&response);
        message->Payload = static_cast<uint8_t *>(pvPortMalloc(message->PayloadLength));
        if (message->Payload == nullptr)
        {
            message->PayloadLength = 0;
            message->StatusCode = StatusCodes::EspOutOfMemory;
        }
        else
        {
            Encoders::EncodeIntegerAndErrnoResponse(&response, message->Payload);
            message->StatusCode = StatusCodes::CompletedOk;
        }
    }
    message->MessageType = MessageTypes::Response;
    _messageDispatcher->QueueMessageForStm32(message);

    TRACE_MESSAGE("Poll: Exit");
}

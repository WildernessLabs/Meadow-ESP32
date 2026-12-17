/*
 *  TestPosix.cpp
 *
 *  Implementation of the test methods for the POSIX socket API.
 *
 *  These tests drive the socket calls the way the STM32 does, by queueing messages for
 *  the WiFi request handler and reading the responses back off the outbound queue, so
 *  the encoding, the dispatch and the handlers are all exercised together.
 *
 *  The Encoders class only builds what the ESP32 sends and only reads what it
 *  receives, so there is nothing there to encode a request or decode a response.  The
 *  TestEncoders namespace does that using the same primitives the encoders are built
 *  from, which also means these tests fail if the wire format changes underneath them.
 *
 *  Read and Write are deprecated and are deliberately not covered.  Sending uses Send,
 *  and receiving is tested through both RecvFrom and RecvMsg.
 */

#include "sdkconfig.h"

#include <cstdio>
#include <cstring>
#include <string>
#include "esp_system.h"
#include "esp_timer.h"
#include "unity.h"

#include "MockMessageDispatcher.hpp"
#include "Esp32Messaging.hpp"
#include "Encoders.hpp"
#include "SharedEnums.hpp"
#include "WiFiRequestHandler.hpp"
#include "NvsManager.hpp"
#include "Mapping.hpp"
#include "Utils.hpp"

#include "TestAssertions.hpp"
#include "TestEncoders.hpp"
#include "TestHarness.hpp"
#include "UnitTestConfiguration.hpp"
#include "TestWiFiHelpers.hpp"

//
//  These tests need a radio and a web server on the local network, so they are not
//  tagged [Emulated] and do not run under QEMU.
//
#define CLASS_OF_TESTS "[POSIX][HardwareOnly]"

//
//  The soak test runs for a long time and is left out of ordinary runs.  Select it with
//  the [Slow] tag when it is wanted.
//
#define SLOW_TESTS "[POSIX][HardwareOnly][Slow]"

//
//  The web server is described in the configuration file on the device, so its address
//  does not end up in source control.  The address and the port come from there; the page
//  asked for here is the server's default one.
//
//  The configuration also carries SimpleWebPage for a named resource, which a later test
//  fetching something other than the default page would use.
//
#define TEST_WEB_PAGE "/"

//
//  Content the default page is expected to contain.  Any server returning this markup
//  will do.
//
#define TEST_EXPECTED_HEADING "<h1>Simple Web Page</h1>"
#define TEST_EXPECTED_PARAGRAPH "<p>This is a small web page.</p>"

//
//  Socket type and protocol are passed to socket() without being mapped, so these are
//  the values lwIP expects.
//
#define LWIP_SOCK_STREAM 1
#define LWIP_IPPROTO_TCP 6
#define LWIP_SOCK_DGRAM 2
#define LWIP_IPPROTO_UDP 17

//
//  Largest amount of data asked for in one call, and the most calls to make before
//  giving up on the response being complete.
//
#define RECEIVE_CHUNK_SIZE 512
#define MAXIMUM_RECEIVES 32

//
//  Time allowed for a socket operation to produce a response.
//
#define SOCKET_RESPONSE_TIMEOUT 10000

/**
 * @brief Make a socket call and read back the result and errno it produced.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param function Socket function being called.
 * @param payload Encoded request, which the message takes ownership of.
 * @param payloadLength Length of the encoded request.
 * @param callResult Filled in with the result and errno from the response.
 *
 * @return True if a response arrived, false if the call timed out.
 */
static bool SocketCall(MockMessageDispatcher *dispatcher, const WiFiFunction::WiFiFunction function, uint8_t *payload, const uint32_t payloadLength, SocketCallResult *callResult)
{
    return (SendRequestForResultAndErrno(dispatcher, Esp32Interfaces::WiFi, function, payload, payloadLength, SOCKET_RESPONSE_TIMEOUT, callResult));
}

/**
 * @brief Open a socket to the test web server and send a request for the default page.
 *
 * @param dispatcher Dispatcher to queue the requests on.
 *
 * @return Handle of the connected socket.
 */
static int32_t SendPageRequest(MockMessageDispatcher *dispatcher)
{
    SocketCallResult callResult = {};

    uint8_t *payload = TestEncoders::EncodeSocketRequest(TestEncoders::NUTTX_AF_INET, LWIP_SOCK_STREAM, LWIP_IPPROTO_TCP);
    if (!SocketCall(dispatcher, WiFiFunction::Socket, payload, TestEncoders::ENCODED_SOCKET_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the socket request.");
    }
    if (callResult.Result < 0)
    {
        printf("socket() failed, errno %" PRIi32 "\n", callResult.ResponseErrno);
        TEST_FAIL_MESSAGE("Could not create the socket.");
    }
    const int32_t socketHandle = callResult.Result;
    printf("Socket %" PRIi32 " created.\n", socketHandle);

    payload = TestEncoders::EncodeConnectRequest(socketHandle, UnitTestConfiguration::WebServerIpAddress(), UnitTestConfiguration::WebServerPort());
    if (!SocketCall(dispatcher, WiFiFunction::Connect, payload, TestEncoders::ENCODED_CONNECT_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the connect request.");
    }
    if (callResult.Result < 0)
    {
        printf("connect() failed, errno %" PRIi32 "\n", callResult.ResponseErrno);
        TEST_FAIL_MESSAGE("Could not connect to the web server.");
    }
    printf("Connected to %s:%" PRIu32 ".\n", UnitTestConfiguration::WebServerIpAddress(), UnitTestConfiguration::WebServerPort());

    //
    //  Closing the connection afterwards is requested so the server ends the response
    //  rather than leaving the receive waiting for more.
    //
    char httpRequest[256];
    if (UnitTestConfiguration::WebServerPort() == 80)
    {
        snprintf(httpRequest, sizeof(httpRequest), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", TEST_WEB_PAGE, UnitTestConfiguration::WebServerIpAddress());
    }
    else
    {
        snprintf(httpRequest, sizeof(httpRequest), "GET %s HTTP/1.1\r\nHost: %s:%" PRIu32 "\r\nConnection: close\r\n\r\n", TEST_WEB_PAGE, UnitTestConfiguration::WebServerIpAddress(), UnitTestConfiguration::WebServerPort());
    }

    uint32_t requestLength = strlen(httpRequest);
    uint32_t encodedLength = 0;
    payload = TestEncoders::EncodeSendRequest(socketHandle, httpRequest, requestLength, &encodedLength);
    if (!SocketCall(dispatcher, WiFiFunction::Send, payload, encodedLength, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the send request.");
    }
    TEST_ASSERT_EQUAL_INT32(static_cast<int32_t>(requestLength), callResult.Result);

    return (socketHandle);
}

/**
 * @brief Close a socket and check the call succeeded.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param socketHandle Socket to close.
 */
static void CloseSocket(MockMessageDispatcher *dispatcher, const int32_t socketHandle)
{
    SocketCallResult callResult = {};
    uint8_t *payload = TestEncoders::EncodeCloseRequest(socketHandle);

    if (!SocketCall(dispatcher, WiFiFunction::Close, payload, TestEncoders::ENCODED_CLOSE_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the close request.");
    }
    TEST_ASSERT_EQUAL_INT32(0, callResult.Result);
}

/**
 * @brief Send an ioctl request and decode the response.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param command Ioctl command to send.
 *
 * @return Decoded response, nullptr if the call timed out, the response could not be
 *  decoded, or the request failed before reaching WiFiRequestHandler::Ioctl. The caller
 *  owns the returned object and, when it is not null, its Addr field.
 */
static Esp32Messaging::IoctlResponse *SendIoctlRequest(MockMessageDispatcher *dispatcher, const int32_t command)
{
    uint8_t *payload = TestEncoders::EncodeIoctlRequest(command);
    if (payload == nullptr)
    {
        return (nullptr);
    }

    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::Ioctl, payload, TestEncoders::ENCODED_IOCTL_REQUEST_SIZE, SOCKET_RESPONSE_TIMEOUT);
    if (response == nullptr)
    {
        return (nullptr);
    }

    Esp32Messaging::IoctlResponse *ioctlResponse = nullptr;
    if ((response->StatusCode == StatusCodes::CompletedOk) && (response->Payload != nullptr))
    {
        ioctlResponse = TestEncoders::ExtractIoctlResponse(response->Payload);
    }
    Message::DeleteMessage(response);

    return (ioctlResponse);
}

/**
 * @brief Release an IoctlResponse and its Addr field.
 *
 * @param ioctlResponse Pointer to the pointer to the object to release.  Set to nullptr
 *  once released.
 */
static void FreeIoctlResponse(Esp32Messaging::IoctlResponse **ioctlResponse)
{
    if ((ioctlResponse == nullptr) || (*ioctlResponse == nullptr))
    {
        return;
    }
    Utils::DeleteAndNullifyPointer((*ioctlResponse)->Addr);
    Utils::DeleteAndNullifyPointer(*ioctlResponse);
}

/**
 * @brief Check the page that was fetched is the one the server was expected to return.
 *
 * @param page Everything received from the server.
 * @param complete Whether the server closed the connection.
 */
static void CheckPageContents(const std::string &page, const bool complete)
{
    printf("Received %u bytes from the server.\n", static_cast<unsigned>(page.length()));

    TEST_ASSERT_TRUE_MESSAGE(complete, "The server did not close the connection.");
    TEST_ASSERT_TRUE_MESSAGE(page.contains("200 OK"), "The server did not return 200 OK.");
    TEST_ASSERT_TRUE_MESSAGE(page.contains(TEST_EXPECTED_HEADING), "The page did not contain the expected heading.");
    TEST_ASSERT_TRUE_MESSAGE(page.contains(TEST_EXPECTED_PARAGRAPH), "The page did not contain the expected paragraph.");
}

/**
 * @brief Fetch the default page from the test web server once.
 *
 *  Runs the whole sequence the STM32 would: create a socket, connect it to the server,
 *  send an HTTP request, receive until the server closes the connection, and close the
 *  socket.  Failures are reported here rather than asserted so that a caller running
 *  this repeatedly can say which attempt went wrong.
 *
 * @param dispatcher Dispatcher to queue the requests on.
 * @param receiveFunction Receive call to use, either RecvFrom or RecvMsg.
 * @param page Filled in with everything the server sent.
 *
 * @return True if the page was fetched and the server closed the connection.
 */
static bool FetchPageOnce(MockMessageDispatcher *dispatcher, const WiFiFunction::WiFiFunction receiveFunction, std::string *page)
{
    const int32_t socketHandle = SendPageRequest(dispatcher);
    const uint32_t requestSize = (receiveFunction == WiFiFunction::RecvMsg) ? TestEncoders::ENCODED_RECV_MSG_REQUEST_SIZE : TestEncoders::ENCODED_RECV_FROM_REQUEST_SIZE;

    bool complete = false;
    bool failed = false;

    for (int receives = 0; (receives < MAXIMUM_RECEIVES) && !complete && !failed; receives++)
    {
        uint8_t *payload = (receiveFunction == WiFiFunction::RecvMsg) ? TestEncoders::EncodeRecvMsgRequest(socketHandle, RECEIVE_CHUNK_SIZE) : TestEncoders::EncodeRecvFromRequest(socketHandle, RECEIVE_CHUNK_SIZE);

        Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, receiveFunction, payload, requestSize, SOCKET_RESPONSE_TIMEOUT);
        if (response == nullptr)
        {
            printf("No response to the receive request.\n");
            failed = true;
            break;
        }

        if ((response->StatusCode != StatusCodes::CompletedOk) || (response->Payload == nullptr))
        {
            printf("Receive returned status %d.\n", static_cast<int>(response->StatusCode));
            Message::DeleteMessage(response);
            failed = true;
            break;
        }

        const uint32_t bufferLength = Encoders::ExtractUInt32(response->Payload);
        const int32_t result = Encoders::ExtractInt32(response->Payload + 4 + bufferLength);
        const int32_t responseErrno = Encoders::ExtractInt32(response->Payload + 8 + bufferLength);

        if (result < 0)
        {
            printf("Receive failed, errno %" PRIi32 "\n", responseErrno);
            Message::DeleteMessage(response);
            failed = true;
            break;
        }

        if (result > 0)
        {
            page->append(reinterpret_cast<const char *>(response->Payload + 4), result);
        }

        //
        //  A receive of zero bytes means the server has closed the connection.
        //
        complete = (result == 0);
        Message::DeleteMessage(response);
    }

    CloseSocket(dispatcher, socketHandle);

    return (complete && !failed);
}

/**
 * @brief Create the dispatcher and join the access point named in the configuration.
 *
 * @return Pointer to the dispatcher the tests should use.
 */
static MockMessageDispatcher *SetupConnectedDispatcher()
{
    NvsManager::Setup();

    MockMessageDispatcher *dispatcher = SetupMessageDispatcher();
    TEST_ASSERT_NOT_NULL(dispatcher);

    if (!ConnectToTestAccessPoint(dispatcher))
    {
        TEST_FAIL_MESSAGE("Could not connect to the access point named in the configuration.");
    }

    return (dispatcher);
}

/**
 * @brief Open a UDP socket for the sendto/sendmsg tests, which do not need a live peer.
 *
 * @param dispatcher Dispatcher to queue the request on.
 *
 * @return Handle of the socket.
 */
static int32_t OpenUdpSocket(MockMessageDispatcher *dispatcher)
{
    SocketCallResult callResult = {};
    uint8_t *payload = TestEncoders::EncodeSocketRequest(TestEncoders::NUTTX_AF_INET, LWIP_SOCK_DGRAM, LWIP_IPPROTO_UDP);

    if (!SocketCall(dispatcher, WiFiFunction::Socket, payload, TestEncoders::ENCODED_SOCKET_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the socket request.");
    }
    if (callResult.Result < 0)
    {
        printf("socket() failed, errno %" PRIi32 "\n", callResult.ResponseErrno);
        TEST_FAIL_MESSAGE("Could not create the UDP socket.");
    }

    return (callResult.Result);
}

//
//  NuttX POLLIN, as Mapping::_pollEvents maps it.
//
#define NUTTX_POLLIN 0x01

/**
 * @brief Check that a poll setup succeeds for a socket that is open, and that the
 *        matching teardown also succeeds.
 *
 *  Regression check for issue #282.  PollSetup opens a wake socket to get the second
 *  file descriptor poll() needs alongside the caller's socket, and used to trust
 *  getaddrinfo("localhost", ...) succeeding whenever it returned a value greater than or
 *  equal to zero - true of every getaddrinfo error code as well as success, so a lookup
 *  failure fell through to calling socket() on an addrinfo chain that was never filled
 *  in.  The fix drops the lookup entirely and opens the socket directly.
 *
 * @note This does not reproduce the lookup failing - "localhost" resolves without a
 *       network, in both the old and the new code, so nothing in this harness can make
 *       getaddrinfo fail on demand.  What it does check is that Poll, PollSetup and
 *       PollTeardown still work end to end after the change, since nothing on the
 *       success path had a test before this one.
 */
TEST_CASE("Poll sets up and tears down for an open socket", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    const uint32_t setupMessageId = 0x00000282;

    SocketCallResult callResult = {};
    uint8_t *payload = TestEncoders::EncodePollRequest(socketHandle, NUTTX_POLLIN, true, setupMessageId);
    TEST_ASSERT_NOT_NULL(payload);
    if (!SocketCall(dispatcher, WiFiFunction::Poll, payload, TestEncoders::ENCODED_POLL_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the poll setup request.");
    }
    TEST_ASSERT_EQUAL_INT32_MESSAGE(0, callResult.Result, "PollSetup failed, so OpenWakeSocket did not return a usable descriptor.");

    payload = TestEncoders::EncodePollRequest(socketHandle, NUTTX_POLLIN, false, setupMessageId);
    TEST_ASSERT_NOT_NULL(payload);
    if (!SocketCall(dispatcher, WiFiFunction::Poll, payload, TestEncoders::ENCODED_POLL_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the poll teardown request.");
    }
    //
    //  A teardown that stopped the poll is a success.  It used to return whatever write() returned
    //  for a byte that never reached the poll, which was 1 (issue #239).
    //
    TEST_ASSERT_EQUAL_INT32(0, callResult.Result);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that sendto refuses a destination address it cannot decode into a usable
 *        AF_INET address, rather than sending with no destination at all.
 *
 *  Regression check for issue #283.  A destination whose family does not map to AF_INET
 *  used to leave psa null and lenSa 0 while still calling sendto, which either fails
 *  with a confusing errno or silently reaches whatever peer the socket happens to
 *  already be connected to.  0xff is not a family Mapping::AddressFamily maps to
 *  anything, so the fix's rejection path is what has to answer this request.
 *
 *  Also checks issue #284: the errno reported for this is EAFNOSUPPORT, not EFAULT -
 *  the address decoded fine, it just names a family this handler cannot use.
 */
TEST_CASE("SendTo refuses a destination address with an unmapped family", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    Esp32Messaging::SockAddr sa = {};
    sa.Family = 0xff;
    uint8_t addressBuffer[31];
    Encoders::EncodeSockAddr(&sa, addressBuffer);

    const char data[] = "test";
    uint32_t encodedLength = 0;
    uint8_t *payload = TestEncoders::EncodeSendToRequest(socketHandle, data, sizeof(data) - 1, addressBuffer, sizeof(addressBuffer), &encodedLength);
    TEST_ASSERT_NOT_NULL(payload);

    SocketCallResult callResult = {};
    if (!SocketCall(dispatcher, WiFiFunction::SendTo, payload, encodedLength, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the sendto request.");
    }
    TEST_ASSERT_EQUAL_INT32(-1, callResult.Result);
    TEST_ASSERT_EQUAL_INT32(TestEncoders::NUTTX_EAFNOSUPPORT, callResult.ResponseErrno);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that sendmsg refuses a destination name that decodes cleanly but names an
 *        address family other than AF_INET, and that the errno for it is EAFNOSUPPORT.
 *
 *  Regression check for issue #284.  Unlike "SendMsg refuses a name shorter than a NuttX
 *  sockaddr_in" below, this name is a full 16 bytes - it decodes - it just is not
 *  AF_INET, which used to be reported as EFAULT indistinguishably from a malformed name.
 */
TEST_CASE("SendMsg refuses a name with an unmapped family", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    uint8_t name[16] = {};
    Encoders::EncodeUInt16(TestEncoders::NUTTX_AF_INET6, name);

    const char data[] = "test";
    uint32_t encodedLength = 0;
    uint8_t *payload = TestEncoders::EncodeSendMsgRequest(socketHandle, name, sizeof(name), data, sizeof(data) - 1, &encodedLength);
    TEST_ASSERT_NOT_NULL(payload);

    SocketCallResult callResult = {};
    if (!SocketCall(dispatcher, WiFiFunction::SendMsg, payload, encodedLength, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the sendmsg request.");
    }
    TEST_ASSERT_EQUAL_INT32(-1, callResult.Result);
    TEST_ASSERT_EQUAL_INT32(TestEncoders::NUTTX_EAFNOSUPPORT, callResult.ResponseErrno);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that socket() refuses to create an AF_INET6 socket.
 *
 *  Regression check for issue #284.  The wire format and lwip both support AF_INET6, but
 *  nothing downstream of Socket() - Bind, Connect, SendTo, SendMsg, Accept,
 *  GetSockName/GetPeerName - can decode or report anything but an AF_INET address, so
 *  Socket() has to refuse the domain rather than let an unusable socket be created.
 */
TEST_CASE("Socket refuses an AF_INET6 domain", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    uint8_t *payload = TestEncoders::EncodeSocketRequest(TestEncoders::NUTTX_AF_INET6, LWIP_SOCK_DGRAM, LWIP_IPPROTO_UDP);
    TEST_ASSERT_NOT_NULL(payload);

    SocketCallResult callResult = {};
    if (!SocketCall(dispatcher, WiFiFunction::Socket, payload, TestEncoders::ENCODED_SOCKET_REQUEST_SIZE, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the socket request.");
    }
    TEST_ASSERT_EQUAL_INT32(-1, callResult.Result);
    TEST_ASSERT_EQUAL_INT32(TestEncoders::NUTTX_EAFNOSUPPORT, callResult.ResponseErrno);
}

/**
 * @brief Check that send refuses a declared length that disagrees with the buffer it
 *        was given, rather than reading past the end of it.
 *
 *  Regression check for issue #238.  request->Buffer is allocated with BufferLength
 *  bytes; Length is a separate wire field passed straight to send().  A Length larger
 *  than BufferLength used to read past the end of the heap block and transmit whatever
 *  followed it, and a negative Length converts to a huge size_t at the send() call and
 *  does the same through a different door.  Both are now rejected with InvalidRequest,
 *  and no payload, before send() is called.
 */
TEST_CASE("Send refuses a declared length that does not match the buffer", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    const char data[] = "test";
    uint32_t encodedLength = 0;

    uint8_t *oversized = TestEncoders::EncodeSendRequestWithDeclaredLength(socketHandle, data, sizeof(data) - 1, 10000, &encodedLength);
    TEST_ASSERT_NOT_NULL(oversized);
    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::Send, oversized, encodedLength, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::Send, StatusCodes::InvalidRequest);
    ASSERT_NO_PAYLOAD(response);
    Message::DeleteMessage(response);

    uint8_t *negative = TestEncoders::EncodeSendRequestWithDeclaredLength(socketHandle, data, sizeof(data) - 1, -1, &encodedLength);
    TEST_ASSERT_NOT_NULL(negative);
    response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::Send, negative, encodedLength, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::Send, StatusCodes::InvalidRequest);
    ASSERT_NO_PAYLOAD(response);
    Message::DeleteMessage(response);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that sendto refuses a declared length that disagrees with the buffer it
 *        was given, rather than reading past the end of it.
 *
 *  Regression check for issue #238.  See "Send refuses a declared length that does not
 *  match the buffer" above; this is the same check for sendto().
 */
TEST_CASE("SendTo refuses a declared length that does not match the buffer", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    const char data[] = "test";
    uint32_t encodedLength = 0;

    uint8_t *oversized = TestEncoders::EncodeSendToRequestWithDeclaredLength(socketHandle, data, sizeof(data) - 1, 10000, nullptr, 0, &encodedLength);
    TEST_ASSERT_NOT_NULL(oversized);
    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::SendTo, oversized, encodedLength, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::SendTo, StatusCodes::InvalidRequest);
    ASSERT_NO_PAYLOAD(response);
    Message::DeleteMessage(response);

    uint8_t *negative = TestEncoders::EncodeSendToRequestWithDeclaredLength(socketHandle, data, sizeof(data) - 1, -1, nullptr, 0, &encodedLength);
    TEST_ASSERT_NOT_NULL(negative);
    response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::SendTo, negative, encodedLength, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::SendTo, StatusCodes::InvalidRequest);
    ASSERT_NO_PAYLOAD(response);
    Message::DeleteMessage(response);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that sendmsg refuses a destination name shorter than a NuttX
 *        sockaddr_in, rather than treating it as a usable address.
 *
 *  Regression check for issue #283.  MapMsgNameToSockAddr used to accept any name of 8
 *  bytes or more as decoded, even though a real NuttX sockaddr_in is 16 bytes.  An
 *  8-byte name is exactly the boundary that used to be (wrongly) accepted.
 */
TEST_CASE("SendMsg refuses a name shorter than a NuttX sockaddr_in", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    uint8_t shortName[8] = {};
    Encoders::EncodeUInt16(TestEncoders::NUTTX_AF_INET, shortName);

    const char data[] = "test";
    uint32_t encodedLength = 0;
    uint8_t *payload = TestEncoders::EncodeSendMsgRequest(socketHandle, shortName, sizeof(shortName), data, sizeof(data) - 1, &encodedLength);
    TEST_ASSERT_NOT_NULL(payload);

    SocketCallResult callResult = {};
    if (!SocketCall(dispatcher, WiFiFunction::SendMsg, payload, encodedLength, &callResult))
    {
        TEST_FAIL_MESSAGE("No response to the sendmsg request.");
    }
    TEST_ASSERT_EQUAL_INT32(-1, callResult.Result);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that FreeAddrInfo refuses a handle it never issued, rather than trusting
 *        whatever value the STM32 sends back.
 *
 *  Regression check for issue #220.  GetAddrInfo now hands the STM32 an opaque handle
 *  instead of the real heap address of the addrinfo chain, and FreeAddrInfo has to
 *  refuse a handle it is not currently holding - never issued, already freed, or
 *  replayed from before an ESP32 restart - rather than calling freeaddrinfo on whatever
 *  address that value happens to decode to.
 *
 * @note This does not need a DNS lookup or a live connection, only a WiFi request
 *       handler, but sending it any WiFi-interface message brings the handler up the same
 *       way every other test in this file does - through MockMessageDispatcher, which
 *       creates it and calls Setup() the first time it sees one.  Setup() touches the
 *       radio and the antenna GPIOs, so this is CLASS_OF_TESTS like the rest of the file
 *       rather than [Emulated].
 */
TEST_CASE("FreeAddrInfo refuses a handle it never issued", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupMessageDispatcher();
    TEST_ASSERT_NOT_NULL(dispatcher);

    auto *payload = static_cast<uint8_t *>(pvPortMalloc(sizeof(uint32_t)));
    TEST_ASSERT_NOT_NULL(payload);
    Encoders::EncodeUInt32(0xdeadbeef, payload);

    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::FreeAddrInfo, payload, sizeof(uint32_t), SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The FreeAddrInfo request was never answered.");

    TEST_ASSERT_EQUAL(StatusCodes::InvalidRequest, response->StatusCode);

    Message::DeleteMessage(response);
}

/**
 * @brief Check that Close responds even when the request has no payload, rather than
 *        leaving the STM32 waiting forever.
 *
 *  Regression check for issue #245.  QueueMessageForStm32 used to sit inside the
 *  success branch only, so a request that failed before reaching close() itself never
 *  got a reply and the Message leaked.  A null payload is the simplest way to reach
 *  that path without a live socket.
 *
 * @note This does not cover the EspOutOfMemory path (a failed ExtractCloseRequest
 *       allocation), because nothing in this harness can make that allocation fail on
 *       demand.  The null-payload path exercises the same previously-unreachable send.
 */
TEST_CASE("Close responds when the request has no payload", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupMessageDispatcher();
    TEST_ASSERT_NOT_NULL(dispatcher);

    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::Close, nullptr, 0, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The Close request was never answered.");

    TEST_ASSERT_EQUAL(StatusCodes::InvalidRequest, response->StatusCode);

    Message::DeleteMessage(response);
}

/**
 * @brief Check that an ioctl for the network mask succeeds while connected.
 *
 *  Regression check for issue #278.  esp_netif_get_ip_info succeeding is the ordinary
 *  case for a connected interface, and it is the success path the fix for a failed
 *  query sits next to, so a mistake in the new failure handling would show up here as
 *  a broken success case.
 *
 * @note There is no test for the failure path (esp_netif_get_ip_info itself failing)
 *       because nothing in this test harness can make a real, connected interface fail
 *       that call on demand.
 */
TEST_CASE("Ioctl returns the network mask", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    Esp32Messaging::IoctlResponse *response = SendIoctlRequest(dispatcher, SIOCGIFNETMASK);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The Ioctl request was never answered.");

    TEST_ASSERT_EQUAL_INT32(0, response->Result);
    TEST_ASSERT_GREATER_THAN(0, response->AddrLength);
    TEST_ASSERT_NOT_NULL(response->Addr);

    FreeIoctlResponse(&response);
}

/**
 * @brief Check that an ioctl for the IP address succeeds while connected.
 */
TEST_CASE("Ioctl returns the IP address", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    Esp32Messaging::IoctlResponse *response = SendIoctlRequest(dispatcher, SIOCGIFADDR);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The Ioctl request was never answered.");

    TEST_ASSERT_EQUAL_INT32(0, response->Result);
    TEST_ASSERT_GREATER_THAN(0, response->AddrLength);
    TEST_ASSERT_NOT_NULL(response->Addr);

    FreeIoctlResponse(&response);
}

/**
 * @brief Check that an ioctl for the hardware address succeeds and is a MAC-length
 *  address, regardless of the state of the network interface.
 */
TEST_CASE("Ioctl returns the hardware address", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    Esp32Messaging::IoctlResponse *response = SendIoctlRequest(dispatcher, SIOCGIFHWADDR);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The Ioctl request was never answered.");

    TEST_ASSERT_EQUAL_INT32(0, response->Result);
    TEST_ASSERT_EQUAL_UINT32(6, response->AddrLength);
    TEST_ASSERT_NOT_NULL(response->Addr);

    FreeIoctlResponse(&response);
}

/**
 * @brief Check that an ioctl for the interface flags reports the interface as up while
 *  connected.
 */
TEST_CASE("Ioctl returns the interface flags", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    Esp32Messaging::IoctlResponse *response = SendIoctlRequest(dispatcher, SIOCGIFFLAGS);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The Ioctl request was never answered.");

    TEST_ASSERT_EQUAL_INT32(0, response->Result);
    TEST_ASSERT_EQUAL_INT32(IFF_UP, response->Flags);

    FreeIoctlResponse(&response);
}

/**
 * @brief Check that an ioctl command the handler does not recognise is refused rather
 *  than reported as though it had succeeded.
 */
TEST_CASE("Ioctl refuses an unknown command", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    //
    //  Not one of the SIOCGIF* values WiFiRequestHandler.hpp defines, so this falls
    //  through to the switch's default case.
    //
    const int32_t unknownCommand = 0x7fffffff;
    Esp32Messaging::IoctlResponse *response = SendIoctlRequest(dispatcher, unknownCommand);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The Ioctl request was never answered.");

    TEST_ASSERT_EQUAL_INT32(-1, response->Result);

    FreeIoctlResponse(&response);
}

/**
 * @brief Fetch the default page from the test web server using recvfrom.
 */
TEST_CASE("Fetch a web page using recvfrom", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    std::string page;
    const bool complete = FetchPageOnce(dispatcher, WiFiFunction::RecvFrom, &page);

    CheckPageContents(page, complete);
}

/**
 * @brief Fetch the default page from the test web server using recvmsg.
 *
 *  The same sequence as the recvfrom test, so that the two receive paths are compared
 *  against the same server and the same page.
 */
TEST_CASE("Fetch a web page using recvmsg", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    std::string page;
    const bool complete = FetchPageOnce(dispatcher, WiFiFunction::RecvMsg, &page);

    CheckPageContents(page, complete);
}

/**
 * @brief Check that recvfrom refuses a requested length that cannot fit in the protocol's
 *        payload maximum, rather than allocating it and later failing to encode a response.
 *
 *  Regression check for issue #286.  The socket does not need a live peer since the length
 *  is rejected before recvfrom() is ever called, so a UDP socket is enough.
 */
TEST_CASE("RecvFrom refuses a length that does not fit the payload maximum", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    uint8_t *oversized = TestEncoders::EncodeRecvFromRequest(socketHandle, Message::MAXIMUM_PAYLOAD_LENGTH + 1);
    TEST_ASSERT_NOT_NULL(oversized);
    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::RecvFrom, oversized, TestEncoders::ENCODED_RECV_FROM_REQUEST_SIZE, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::RecvFrom, StatusCodes::InvalidRequest);
    Message::DeleteMessage(response);

    uint8_t *negative = TestEncoders::EncodeRecvFromRequest(socketHandle, -1);
    TEST_ASSERT_NOT_NULL(negative);
    response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::RecvFrom, negative, TestEncoders::ENCODED_RECV_FROM_REQUEST_SIZE, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::RecvFrom, StatusCodes::InvalidRequest);
    Message::DeleteMessage(response);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that recvmsg refuses a requested length that cannot fit in the protocol's
 *        payload maximum, rather than allocating it and later failing to encode a response.
 *
 *  Regression check for issue #286.  See "RecvFrom refuses a length that does not fit the
 *  payload maximum" above; this is the same check for recvmsg.
 */
TEST_CASE("RecvMsg refuses a length that does not fit the payload maximum", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    uint8_t *oversized = TestEncoders::EncodeRecvMsgRequest(socketHandle, Message::MAXIMUM_PAYLOAD_LENGTH + 1);
    TEST_ASSERT_NOT_NULL(oversized);
    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::RecvMsg, oversized, TestEncoders::ENCODED_RECV_MSG_REQUEST_SIZE, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::RecvMsg, StatusCodes::InvalidRequest);
    Message::DeleteMessage(response);

    uint8_t *negative = TestEncoders::EncodeRecvMsgRequest(socketHandle, -1);
    TEST_ASSERT_NOT_NULL(negative);
    response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::RecvMsg, negative, TestEncoders::ENCODED_RECV_MSG_REQUEST_SIZE, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL(response);
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::RecvMsg, StatusCodes::InvalidRequest);
    Message::DeleteMessage(response);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Fetch the page repeatedly to look for leaks and handle exhaustion.
 *
 *  Each iteration opens a socket, fetches the page and closes the socket again, so
 *  anything the socket path fails to release accumulates.  A leak of only a few bytes
 *  per fetch is invisible in a single run but obvious over thousands, and a socket
 *  handle that is not returned shows up as socket creation starting to fail.
 *
 *  The two receive paths are alternated so both are covered, and the free heap is
 *  reported as the run progresses so a slow leak can be seen developing rather than
 *  only being caught by the check at the end.
 *
 *  This takes a long time and needs the web server, so it is tagged [Slow] and is left
 *  out of ordinary runs.
 */
TEST_CASE("Fetch a web page repeatedly", SLOW_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    //
    //  One fetch before the measurements start, so that anything allocated once and
    //  kept is not counted as a leak.
    //
    std::string warmUp;
    if (!FetchPageOnce(dispatcher, WiFiFunction::RecvFrom, &warmUp))
    {
        TEST_FAIL_MESSAGE("The first fetch failed, so there is nothing to soak test.");
    }

    const uint32_t iterations = UnitTestConfiguration::PosixIterations();
    const uint32_t progressInterval = UnitTestConfiguration::SoakProgressInterval();
    const uint32_t heapAtStart = esp_get_free_heap_size();
    const int64_t startedAt = esp_timer_get_time();

    printf("Fetching the page %" PRIu32 " times, free heap %" PRIu32 " bytes.\n", iterations, heapAtStart);

    for (uint32_t iteration = 1; iteration <= iterations; iteration++)
    {
        const WiFiFunction::WiFiFunction receiveFunction = ((iteration % 2) == 0) ? WiFiFunction::RecvMsg : WiFiFunction::RecvFrom;

        std::string page;
        if (!FetchPageOnce(dispatcher, receiveFunction, &page))
        {
            printf("Fetch %" PRIu32 " of %" PRIu32 " failed using %s.\n", iteration, iterations, (receiveFunction == WiFiFunction::RecvMsg) ? "recvmsg" : "recvfrom");
            TEST_FAIL_MESSAGE("A fetch failed during the soak test.");
        }

        if (!page.contains(TEST_EXPECTED_HEADING))
        {
            printf("Fetch %" PRIu32 " of %" PRIu32 " returned %u bytes without the expected content.\n", iteration, iterations, static_cast<unsigned>(page.length()));
            TEST_FAIL_MESSAGE("A fetch returned the wrong content during the soak test.");
        }

        if ((progressInterval > 0) && ((iteration % progressInterval) == 0))
        {
            const int64_t elapsed = esp_timer_get_time() - startedAt;
            printf("  %" PRIu32 " fetches, free heap %" PRIu32 " bytes, lowest %" PRIu32 ", %" PRId64 " ms per fetch.\n", iteration, esp_get_free_heap_size(), esp_get_minimum_free_heap_size(), (elapsed / 1000) / iteration);
        }
    }

    const uint32_t heapAtEnd = esp_get_free_heap_size();
    const int64_t elapsed = esp_timer_get_time() - startedAt;

    printf("Completed %" PRIu32 " fetches in %" PRId64 " seconds.\n", iterations, elapsed / 1000000);
    printf("Free heap %" PRIu32 " bytes at the start, %" PRIu32 " at the end.\n", heapAtStart, heapAtEnd);

    //
    //  The heap is not expected to come back to exactly where it started, because
    //  allocation patterns leave it slightly differently arranged, but a real leak over
    //  this many fetches is far larger than the allowance the configuration gives.
    //
    if (heapAtEnd < heapAtStart)
    {
        const uint32_t allowance = UnitTestConfiguration::SoakHeapAllowance();
        const uint32_t lost = heapAtStart - heapAtEnd;
        printf("Free heap fell by %" PRIu32 " bytes over %" PRIu32 " fetches, against an allowance of %" PRIu32 ".\n", lost, iterations, allowance);
        TEST_ASSERT_TRUE_MESSAGE(lost <= allowance, "The free heap fell too far, which suggests a leak in the socket path.");
    }
}

/**
 * @brief Open a UDP socket directly with lwIP, without going through the request handler.
 *
 *  This is a real descriptor that the handler never issued, standing in for the ones that
 *  belong to other parts of the firmware: an open file, or a poll request's dummy socket.
 *
 * @return The lwIP descriptor, which the caller must close.
 */
static int OpenUnissuedSocket()
{
    const int descriptor = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT_GREATER_OR_EQUAL_INT_MESSAGE(0, descriptor, "Could not open a socket directly with lwIP.");
    return (descriptor);
}

/**
 * @brief Send a close request for a handle and check it is refused with EBADF.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param socketHandle Handle the handler should not recognise.
 */
static void CheckCloseIsRefused(MockMessageDispatcher *dispatcher, const int32_t socketHandle)
{
    SocketCallResult callResult = {};
    uint8_t *payload = TestEncoders::EncodeCloseRequest(socketHandle);
    TEST_ASSERT_TRUE_MESSAGE(SocketCall(dispatcher, WiFiFunction::Close, payload, TestEncoders::ENCODED_CLOSE_REQUEST_SIZE, &callResult), "No response to the close request.");
    TEST_ASSERT_EQUAL_INT32_MESSAGE(-1, callResult.Result, "A close request for a handle the handler did not issue succeeded.");
    TEST_ASSERT_EQUAL_INT32(Mapping::NuttxErrno(EBADF), callResult.ResponseErrno);
}

/**
 * @brief Check that close refuses a descriptor the handler did not create, and leaves it open.
 *
 *  Regression check for issue #237.  The handle from the STM32 used to be passed straight to
 *  close(), so a request could close any descriptor in the firmware.
 */
TEST_CASE("Close refuses a socket handle the handler did not issue", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int descriptor = OpenUnissuedSocket();

    CheckCloseIsRefused(dispatcher, descriptor);

    TEST_ASSERT_EQUAL_INT_MESSAGE(0, close(descriptor), "The descriptor was closed by a request that should have been refused.");
}

/**
 * @brief Check that send refuses a descriptor the handler did not create.
 */
TEST_CASE("Send refuses a socket handle the handler did not issue", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int descriptor = OpenUnissuedSocket();

    const char data[] = "test";
    uint32_t encodedLength = 0;
    uint8_t *payload = TestEncoders::EncodeSendRequestWithDeclaredLength(descriptor, data, sizeof(data) - 1, sizeof(data) - 1, &encodedLength);
    TEST_ASSERT_NOT_NULL(payload);

    SocketCallResult callResult = {};
    TEST_ASSERT_TRUE_MESSAGE(SocketCall(dispatcher, WiFiFunction::Send, payload, encodedLength, &callResult), "No response to the send request.");
    TEST_ASSERT_EQUAL_INT32_MESSAGE(-1, callResult.Result, "A send request for a handle the handler did not issue succeeded.");
    TEST_ASSERT_EQUAL_INT32(Mapping::NuttxErrno(EBADF), callResult.ResponseErrno);

    TEST_ASSERT_EQUAL_INT(0, close(descriptor));
}

/**
 * @brief Check that a closed handle stays refused after lwIP reuses its descriptor number.
 *
 *  lwIP hands out the lowest free descriptor, so a descriptor opened straight after a close
 *  takes the number the STM32 still holds.  A stale close request must not reach it.
 */
TEST_CASE("A closed socket handle is refused after its descriptor is reused", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);
    CloseSocket(dispatcher, socketHandle);

    const int descriptor = OpenUnissuedSocket();
    TEST_ASSERT_EQUAL_INT_MESSAGE(socketHandle, descriptor, "lwIP did not reuse the descriptor number, so this test cannot check a stale handle.");

    CheckCloseIsRefused(dispatcher, socketHandle);

    TEST_ASSERT_EQUAL_INT_MESSAGE(0, close(descriptor), "A stale handle closed the descriptor that reused its number.");
}

/**
 * @brief Check that sendmsg refuses an iovec count its payload cannot hold.
 *
 *  Regression check for issue #217.  The count used to drive a loop with no bound, so
 *  0xFFFFFFFF walked the address space four bytes at a time until the device faulted.
 *  Through the real handler it must now be answered InvalidRequest.
 */
TEST_CASE("SendMsg refuses an iovec count its payload cannot hold", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    static constexpr uint32_t PAYLOAD_LENGTH = 32;
    auto *payload = static_cast<uint8_t *>(pvPortMalloc(PAYLOAD_LENGTH));
    TEST_ASSERT_NOT_NULL(payload);
    memset(payload, 0, PAYLOAD_LENGTH);
    Encoders::EncodeInt32(socketHandle, payload);
    Encoders::EncodeUInt32(0xffffffff, payload + 16);

    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::SendMsg, payload, PAYLOAD_LENGTH, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "No response to the sendmsg request.");
    ASSERT_RESPONSE(response, Esp32Interfaces::WiFi, WiFiFunction::SendMsg, StatusCodes::InvalidRequest);
    Message::DeleteMessage(response);

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Number of GetAddrInfo requests sent together, before any of their responses are
 *        collected.  More than the thread pool has workers, so every worker is busy.
 */
#define ADDRINFO_BURST 8

/**
 * @brief Number of rounds of GetAddrInfo and FreeAddrInfo bursts.
 */
#define ADDRINFO_ROUNDS 200

/**
 * @brief Queue a GetAddrInfo request for "localhost" without waiting for its response.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param withHints True to send empty hints, false to send none at all.
 */
static void QueueLocalhostGetAddrInfo(MockMessageDispatcher *dispatcher, const bool withHints = true)
{
    //
    //  The STM32's layout: node name, service name, the hints length, then the hints as an
    //  encoded AddrInfo, or a hints length of 0 for none.  Empty hints ask for any family and
    //  any socket type, the same as no hints.
    //
    static const char NODE_NAME[] = "localhost";
    static const char SERVICE_NAME[] = "80";
    const Esp32Messaging::AddrInfo hints = {};
    const uint32_t hintsLength = withHints ? Encoders::EncodedAddrInfoBufferSize(&hints) : 0;
    const uint32_t hintsOffset = sizeof(NODE_NAME) + sizeof(SERVICE_NAME) + 4;
    const uint32_t payloadLength = hintsOffset + hintsLength;
    auto *payload = static_cast<uint8_t *>(pvPortMalloc(payloadLength));
    TEST_ASSERT_NOT_NULL(payload);
    memcpy(payload, NODE_NAME, sizeof(NODE_NAME));
    memcpy(payload + sizeof(NODE_NAME), SERVICE_NAME, sizeof(SERVICE_NAME));
    Encoders::EncodeUInt32(hintsLength, payload + sizeof(NODE_NAME) + sizeof(SERVICE_NAME));
    if (withHints)
    {
        TEST_ASSERT_TRUE(Encoders::EncodeAddrInfo(&hints, payload + hintsOffset, hintsLength));
    }

    Message *request = Message::CreateOnHeap(MessageTypes::Header, Esp32Interfaces::WiFi, WiFiFunction::GetAddrInfo, StatusCodes::Failure, 0xff, payload, payloadLength);
    TEST_ASSERT_NOT_NULL(request);
    dispatcher->QueueMessageForEsp32(request);
}

/**
 * @brief Queue a FreeAddrInfo request for a handle without waiting for its response.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param handle Handle a GetAddrInfo response carried.
 */
static void QueueFreeAddrInfo(MockMessageDispatcher *dispatcher, const uint32_t handle)
{
    auto *payload = static_cast<uint8_t *>(pvPortMalloc(sizeof(uint32_t)));
    TEST_ASSERT_NOT_NULL(payload);
    Encoders::EncodeUInt32(handle, payload);

    Message *request = Message::CreateOnHeap(MessageTypes::Header, Esp32Interfaces::WiFi, WiFiFunction::FreeAddrInfo, StatusCodes::Failure, 0xff, payload, sizeof(uint32_t));
    TEST_ASSERT_NOT_NULL(request);
    dispatcher->QueueMessageForEsp32(request);
}

/**
 * @brief Run one round: a burst of GetAddrInfo requests, then a burst of FreeAddrInfo
 *        requests for the handles they returned.
 *
 * @param dispatcher Dispatcher to queue the requests on.
 */
static void RunAddrInfoRound(MockMessageDispatcher *dispatcher)
{
    for (uint32_t index = 0; index < ADDRINFO_BURST; index++)
    {
        QueueLocalhostGetAddrInfo(dispatcher);
    }

    uint32_t handles[ADDRINFO_BURST] = {};
    for (uint32_t index = 0; index < ADDRINFO_BURST; index++)
    {
        Message *response = WaitForResponseTo(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::GetAddrInfo, SOCKET_RESPONSE_TIMEOUT);
        TEST_ASSERT_NOT_NULL_MESSAGE(response, "A GetAddrInfo request was never answered.");
        TEST_ASSERT_EQUAL_MESSAGE(StatusCodes::CompletedOk, response->StatusCode, "GetAddrInfo for localhost failed.");
        //
        //  The response is the errno and the length of the encoded addrinfo, then the
        //  addrinfo itself, which starts with the handle FreeAddrInfo is given back.  The
        //  errno is not checked: on success it is NuttxErrno(0), which the errno table has
        //  no entry for, so it reads EFAULT.
        //
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(12, response->PayloadLength);
        TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(0, Encoders::ExtractUInt32(response->Payload + 4), "GetAddrInfo for localhost returned no address information.");
        handles[index] = Encoders::ExtractUInt32(response->Payload + 8);
        TEST_ASSERT_NOT_EQUAL_MESSAGE(0, handles[index], "GetAddrInfo issued the reserved handle 0.");
        for (uint32_t earlier = 0; earlier < index; earlier++)
        {
            TEST_ASSERT_NOT_EQUAL_MESSAGE(handles[earlier], handles[index], "Two GetAddrInfo requests were issued the same handle.");
        }
        Message::DeleteMessage(response);
    }

    for (const uint32_t handle: handles)
    {
        QueueFreeAddrInfo(dispatcher, handle);
    }
    for (uint32_t index = 0; index < ADDRINFO_BURST; index++)
    {
        Message *response = WaitForResponseTo(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::FreeAddrInfo, SOCKET_RESPONSE_TIMEOUT);
        TEST_ASSERT_NOT_NULL_MESSAGE(response, "A FreeAddrInfo request was never answered.");
        TEST_ASSERT_EQUAL_MESSAGE(StatusCodes::CompletedOk, response->StatusCode, "FreeAddrInfo refused a handle GetAddrInfo had issued.");
        Message::DeleteMessage(response);
    }
}

/**
 * @brief Check that GetAddrInfo and FreeAddrInfo running on several thread pool workers at
 *        once issue and take back handles without losing or duplicating any (issue #168).
 *
 *  The WiFi task hands each POSIX request to the thread pool and takes the next one at
 *  once, so a burst of requests runs on several workers together.  The handle table and
 *  the counter that issues handles had no lock, so concurrent requests could corrupt the
 *  table, issue a handle twice, or lose one.  Every handle issued must be unique and must
 *  be accepted back, and the heap must be where it started.
 */
TEST_CASE("GetAddrInfo and FreeAddrInfo handles survive requests on several workers at once", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    //
    //  One round first, so anything allocated once on first use is not counted as a leak.
    //
    RunAddrInfoRound(dispatcher);
    const uint32_t heapAtStart = esp_get_free_heap_size();

    for (uint32_t round = 0; round < ADDRINFO_ROUNDS; round++)
    {
        RunAddrInfoRound(dispatcher);
    }

    const uint32_t heapAtEnd = esp_get_free_heap_size();
    printf("Free heap %" PRIu32 " bytes before the rounds, %" PRIu32 " after.\n", heapAtStart, heapAtEnd);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32_MESSAGE(heapAtStart - 512, heapAtEnd, "The handle table lost addrinfo chains or table entries.");
}

/**
 * @brief Check that GetAddrInfo answers a request that carries no hints.
 *
 *  POSIX allows getaddrinfo with no hints.  GetAddrInfo used to decode the hints without
 *  checking there were any, so a request with a hints length of 0 crashed the ESP32
 *  (LoadProhibited in Encoders::ExtractAddrInfo).  Found while writing the test above.
 */
TEST_CASE("GetAddrInfo answers a request with no hints", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    QueueLocalhostGetAddrInfo(dispatcher, false);
    Message *response = WaitForResponseTo(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::GetAddrInfo, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The GetAddrInfo request was never answered.");
    TEST_ASSERT_EQUAL(StatusCodes::CompletedOk, response->StatusCode);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(12, response->PayloadLength);
    TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(0, Encoders::ExtractUInt32(response->Payload + 4), "GetAddrInfo for localhost returned no address information.");
    const uint32_t handle = Encoders::ExtractUInt32(response->Payload + 8);
    TEST_ASSERT_NOT_EQUAL(0, handle);
    Message::DeleteMessage(response);

    QueueFreeAddrInfo(dispatcher, handle);
    response = WaitForResponseTo(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::FreeAddrInfo, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "The FreeAddrInfo request was never answered.");
    TEST_ASSERT_EQUAL(StatusCodes::CompletedOk, response->StatusCode);
    Message::DeleteMessage(response);
}

//
//  Socket option levels and names as the STM32 sends them.
//
#define WIRE_SOL_SOCKET 0
#define WIRE_SOL_TCP 3
#define WIRE_SO_ERROR 4
#define WIRE_TCP_NODELAY 0x10

/**
 * @brief Read an integer socket option and check the result of the call.
 *
 * @param dispatcher Dispatcher to queue the request on.
 * @param socketHandle Socket to read the option from.
 * @param level Level of the option, as the STM32 sends it.
 * @param optionName Name of the option, as the STM32 sends it.
 * @param expectedErrno ESP32 errno the call should fail with, 0 if it should succeed.
 *
 * @return Value of the option, 0 if the call was expected to fail.
 */
static int32_t ReadIntegerOption(MockMessageDispatcher *dispatcher, const int32_t socketHandle, const int32_t level, const int32_t optionName, const int expectedErrno)
{
    uint8_t *payload = TestEncoders::EncodeGetSockOptRequest(socketHandle, level, optionName);
    TEST_ASSERT_NOT_NULL(payload);

    Message *response = SendRequest(dispatcher, Esp32Interfaces::WiFi, WiFiFunction::GetSockOpt, payload, TestEncoders::ENCODED_GET_SOCK_OPT_REQUEST_SIZE, SOCKET_RESPONSE_TIMEOUT);
    TEST_ASSERT_NOT_NULL_MESSAGE(response, "No response to the getsockopt request.");
    TEST_ASSERT_EQUAL_INT(StatusCodes::CompletedOk, response->StatusCode);
    TEST_ASSERT_NOT_NULL(response->Payload);

    const int32_t result = Encoders::ExtractInt32(response->Payload);
    const int32_t responseErrno = Encoders::ExtractInt32(response->Payload + 4);
    const uint32_t valueLength = Encoders::ExtractUInt32(response->Payload + 8);
    int32_t value = 0;
    if ((result == 0) && (valueLength == sizeof(int32_t)))
    {
        value = Encoders::ExtractInt32(response->Payload + 12);
    }
    Message::DeleteMessage(response);

    if (expectedErrno == 0)
    {
        TEST_ASSERT_EQUAL_INT32(0, result);
        TEST_ASSERT_EQUAL_UINT32(sizeof(int32_t), valueLength);
    }
    else
    {
        TEST_ASSERT_EQUAL_INT32(-1, result);
        TEST_ASSERT_EQUAL_INT32(Mapping::NuttxErrno(expectedErrno), responseErrno);
    }

    return (value);
}

/**
 * @brief Check that TCP_NODELAY reads back as it was set.
 *
 *  Regression check for Meadow.OS issue #985.  GetSockOpt looked every option up as an SO_*
 *  option whatever its level, so reading TCP_NODELAY failed with ENOPROTOOPT.
 */
TEST_CASE("GetSockOpt reads TCP_NODELAY back", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();

    SocketCallResult callResult = {};
    uint8_t *payload = TestEncoders::EncodeSocketRequest(TestEncoders::NUTTX_AF_INET, LWIP_SOCK_STREAM, LWIP_IPPROTO_TCP);
    TEST_ASSERT_TRUE_MESSAGE(SocketCall(dispatcher, WiFiFunction::Socket, payload, TestEncoders::ENCODED_SOCKET_REQUEST_SIZE, &callResult), "No response to the socket request.");
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(0, callResult.Result);
    const int32_t socketHandle = callResult.Result;

    const int32_t values[] = {1, 0, 1};
    for (const int32_t value : values)
    {
        payload = TestEncoders::EncodeSetSockOptRequest(socketHandle, WIRE_SOL_TCP, WIRE_TCP_NODELAY, value);
        TEST_ASSERT_TRUE_MESSAGE(SocketCall(dispatcher, WiFiFunction::SetSockOpt, payload, TestEncoders::ENCODED_SET_SOCK_OPT_REQUEST_SIZE, &callResult), "No response to the setsockopt request.");
        TEST_ASSERT_EQUAL_INT32(0, callResult.Result);
        TEST_ASSERT_EQUAL_INT32(value, ReadIntegerOption(dispatcher, socketHandle, WIRE_SOL_TCP, WIRE_TCP_NODELAY, 0));
    }

    CloseSocket(dispatcher, socketHandle);
}

/**
 * @brief Check that GetSockOpt does not take an option of one level for an option of another.
 */
TEST_CASE("GetSockOpt refuses an option sent with the wrong level", CLASS_OF_TESTS)
{
    MockMessageDispatcher *dispatcher = SetupConnectedDispatcher();
    const int32_t socketHandle = OpenUdpSocket(dispatcher);

    TEST_ASSERT_EQUAL_INT32(0, ReadIntegerOption(dispatcher, socketHandle, WIRE_SOL_SOCKET, WIRE_SO_ERROR, 0));
    ReadIntegerOption(dispatcher, socketHandle, WIRE_SOL_TCP, WIRE_SO_ERROR, ENOPROTOOPT);
    ReadIntegerOption(dispatcher, socketHandle, WIRE_SOL_SOCKET, WIRE_TCP_NODELAY, ENOPROTOOPT);

    CloseSocket(dispatcher, socketHandle);
}

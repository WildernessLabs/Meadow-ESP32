/*
 *  TestSocketClose.cpp
 *
 *  Tests that a socket is closed when the STM32 asks for it, whether or not the network is connected.
 *
 *  The socket is only opened and closed, so no WiFi connection is needed.
 */

#include "sdkconfig.h"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "unity.h"

#include "Encoders.hpp"
#include "Mapping.hpp"
#include "MockMessageDispatcher.hpp"
#include "TestEncoders.hpp"
#include "WiFiRequestHandler.hpp"

/**
 * @brief Class of tests in this file.
 */
#define CLASS_OF_TESTS "[SocketClose][Emulated]"

/**
 * @brief Gives the tests access to WiFiRequestHandler's sockets and connection state.
 */
class TestSocketClose
{
public:
    /**
     * @brief Make the sockets usable, and give the handler a dispatcher and a connection state with nothing connected.
     */
    static void Start()
    {
        TEST_ASSERT_EQUAL(ESP_OK, esp_netif_init());
        //
        //  The handler makes the mutex when it is constructed, and this test may run without one.
        //
        if (WiFiRequestHandler::_socketHandlesMutex == nullptr)
        {
            WiFiRequestHandler::_socketHandlesMutex = xSemaphoreCreateMutex();
            TEST_ASSERT_NOT_NULL(WiFiRequestHandler::_socketHandlesMutex);
        }
        _dispatcher = new MockMessageDispatcher(nullptr);
        TEST_ASSERT_NOT_NULL(_dispatcher);
        EventGroupHandle_t const disconnected = xEventGroupCreate();
        TEST_ASSERT_NOT_NULL(disconnected);

        _savedDispatcher = WiFiRequestHandler::_messageDispatcher;
        WiFiRequestHandler::_messageDispatcher = _dispatcher;
        _savedEventGroup = WiFiRequestHandler::_xWiFiEventGroup;
        WiFiRequestHandler::_xWiFiEventGroup = disconnected;
    }

    /**
     * @brief Put back what Start() replaced, leaving the test's dispatcher in place for the handlers that cached it.
     */
    static void Finish()
    {
        vEventGroupDelete(WiFiRequestHandler::_xWiFiEventGroup);
        WiFiRequestHandler::_xWiFiEventGroup = _savedEventGroup;
        WiFiRequestHandler::_messageDispatcher = _savedDispatcher;
    }

    /**
     * @brief Give the STM32 a handle for a socket, as the Socket handler does.
     *
     * @param descriptor The socket.
     *
     * @return The handle.
     */
    static int32_t Register(const int descriptor)
    {
        return (WiFiRequestHandler::RegisterSocket(descriptor));
    }

    /**
     * @brief Forget a handle made by Register().
     *
     * @param handle The handle.
     */
    static void Unregister(const int32_t handle)
    {
        WiFiRequestHandler::ReleaseSocket(handle);
    }

    /**
     * @brief Send the Close handler an STM32 request.
     *
     * @param handle Handle of the socket to close.
     *
     * @return The result and errno the STM32 is sent.
     */
    static Esp32Messaging::IntegerAndErrnoResponse RequestClose(const int32_t handle)
    {
        uint8_t *payload = TestEncoders::EncodeCloseRequest(handle);
        TEST_ASSERT_NOT_NULL(payload);
        Message *message = Message::CreateOnHeap(MessageTypes::Header, Esp32Interfaces::WiFi, WiFiFunction::Close, StatusCodes::Failure, 1, payload, TestEncoders::ENCODED_CLOSE_REQUEST_SIZE);
        TEST_ASSERT_NOT_NULL(message);
        WiFiRequestHandler::Close(message);

        TEST_ASSERT_GREATER_THAN_MESSAGE(0, _dispatcher->OutboundMessageQueueLength(), "The close request was not answered.");
        Message *answer = _dispatcher->GetOutboundMessage();
        TEST_ASSERT_NOT_NULL(answer);
        TEST_ASSERT_EQUAL_UINT8(MessageTypes::Response, answer->MessageType);
        TEST_ASSERT_EQUAL_UINT32(StatusCodes::CompletedOk, answer->StatusCode);
        TEST_ASSERT_EQUAL_UINT32(8, answer->PayloadLength);
        Esp32Messaging::IntegerAndErrnoResponse response = {};
        response.Result = Encoders::ExtractInt32(answer->Payload);
        response.ResponseErrno = Encoders::ExtractInt32(answer->Payload + 4);
        Message::DeleteMessage(answer);
        return (response);
    }

private:
    /**
     * @brief The dispatcher the handlers had before the test.
     */
    static IMessageDispatcher *_savedDispatcher;

    /**
     * @brief The dispatcher the test gave them.
     */
    static MockMessageDispatcher *_dispatcher;

    /**
     * @brief The connection state the handler had before the test.
     */
    static EventGroupHandle_t _savedEventGroup;
};

IMessageDispatcher *TestSocketClose::_savedDispatcher = nullptr;
MockMessageDispatcher *TestSocketClose::_dispatcher = nullptr;
EventGroupHandle_t TestSocketClose::_savedEventGroup = nullptr;

/**
 * @brief Check a socket is closed when the network is not connected.
 *
 *  Close used to answer ENETDOWN without closing the socket.  The STM32 does not ask again, so
 *  every socket an application cleaned up after the connection dropped was lost until a reboot.
 */
TEST_CASE("A socket is closed when the network is not connected", CLASS_OF_TESTS)
{
    TestSocketClose::Start();
    const int descriptor = socket(AF_INET, SOCK_DGRAM, 0);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, descriptor);
    const int32_t handle = TestSocketClose::Register(descriptor);

    const Esp32Messaging::IntegerAndErrnoResponse closed = TestSocketClose::RequestClose(handle);
    const bool leftOpen = (fcntl(descriptor, F_GETFL) >= 0);
    const Esp32Messaging::IntegerAndErrnoResponse closedAgain = TestSocketClose::RequestClose(handle);

    if (leftOpen)
    {
        TestSocketClose::Unregister(handle);
        close(descriptor);
    }
    TestSocketClose::Finish();

    TEST_ASSERT_FALSE_MESSAGE(leftOpen, "The socket was left open.");
    TEST_ASSERT_EQUAL_INT32_MESSAGE(0, closed.Result, "The close was reported as a failure.");
    TEST_ASSERT_EQUAL_INT32(0, closed.ResponseErrno);
    TEST_ASSERT_EQUAL_INT32_MESSAGE(-1, closedAgain.Result, "The handle was still known after the close.");
    TEST_ASSERT_EQUAL_INT32(Mapping::NuttxErrno(EBADF), closedAgain.ResponseErrno);
}

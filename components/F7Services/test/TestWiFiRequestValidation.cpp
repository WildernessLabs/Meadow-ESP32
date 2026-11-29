/*
 *  TestWiFiRequestValidation.cpp
 *
 *  Tests that the WiFi request handlers check what they are sent, and what they allocate, before
 *  they use it (issue #389), including the socket timeouts SetSockOpt passes to lwIP.
 */

#include "sdkconfig.h"

#include <cerrno>
#include <cstdint>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/sockets.h"
#include "unity.h"

#include "Encoders.hpp"
#include "MockMessageDispatcher.hpp"
#include "NvsManager.hpp"
#include "Utils.hpp"
#include "WiFiRequestHandler.hpp"

/**
 * @brief Class of tests in this file.
 */
#define CLASS_OF_TESTS "[WiFiRequestValidation][Emulated]"

/**
 * @brief Gives the tests access to WiFiRequestHandler's request handling.
 */
class TestWiFiRequestValidation
{
public:
    /**
     * @brief Send a request with no payload to the handler and return its response.
     *
     *  The handler is created without starting the radio if none exists.  It answers through
     *  the dispatcher given here for the length of the call, and the dispatcher it had is put
     *  back afterwards, as the handlers share it through a static.
     *
     * @param function Function the request is for.
     *
     * @return The response, which the caller deletes.
     */
    static Message *RequestWithNoPayload(const WiFiFunction::WiFiFunction function)
    {
        NvsManager::Setup();
        auto *dispatcher = new MockMessageDispatcher(nullptr);
        TEST_ASSERT_NOT_NULL(dispatcher);

        WiFiRequestHandler *handler = WiFiRequestHandler::_instance;
        if (handler == nullptr)
        {
            handler = new WiFiRequestHandler(dispatcher);
            TEST_ASSERT_NOT_NULL(handler);
        }

        //
        //  Answering sets a bit in the event group, which Setup() creates and these tests do not call.
        //
        const bool madeEventGroup = (WiFiRequestHandler::_xWiFiEventGroup == nullptr);
        if (madeEventGroup)
        {
            WiFiRequestHandler::_xWiFiEventGroup = xEventGroupCreate();
            TEST_ASSERT_NOT_NULL(WiFiRequestHandler::_xWiFiEventGroup);
        }
        IMessageDispatcher * const savedDispatcher = WiFiRequestHandler::_messageDispatcher;
        WiFiRequestHandler::_messageDispatcher = dispatcher;

        Message *request = Message::CreateOnHeap(MessageTypes::Header, Esp32Interfaces::WiFi, function, StatusCodes::Failure, 0, nullptr, 0);
        TEST_ASSERT_NOT_NULL(request);
        if (function == WiFiFunction::SetAntenna)
        {
            WiFiRequestHandler::SetAntennaRequest(request);
        }
        else
        {
            handler->DisconnectFromAccessPoint(request);
        }

        WiFiRequestHandler::_messageDispatcher = savedDispatcher;
        if (madeEventGroup)
        {
            vEventGroupDelete(WiFiRequestHandler::_xWiFiEventGroup);
            WiFiRequestHandler::_xWiFiEventGroup = nullptr;
        }

        TEST_ASSERT_EQUAL_MESSAGE(1, dispatcher->OutboundMessageQueueLength(), "The handler did not answer.");
        return (dispatcher->GetOutboundMessage());
    }

    /**
     * @brief The most access points a scan reports.
     */
    static uint16_t MaximumAccessPoints()
    {
        return (WiFiRequestHandler::MAXIMUM_ACCESS_POINTS);
    }

    /**
     * @brief Limit a count of access points as a scan does.
     */
    static uint16_t Limit(const uint16_t found)
    {
        return (WiFiRequestHandler::LimitAccessPointCount(found));
    }

    /**
     * @brief Decode a receive timeout as SetSockOpt does, from the encoded TimeVal the STM32 sends.
     *
     * @param seconds TvSec to encode.
     * @param microseconds TvUsec to encode.
     * @param length Set to the length of the decoded value.
     * @param errorNumber Set to the errno to report if the value is refused.
     *
     * @return The timeval to pass to lwIP, released with DeleteAndNullifyPointer, or nullptr if refused.
     */
    static struct timeval *ReceiveTimeout(const uint32_t seconds, const uint32_t microseconds, socklen_t *length, int *errorNumber)
    {
        Esp32Messaging::TimeVal timeVal = {.TvSec = seconds, .TvUsec = microseconds};
        uint8_t encoded[8] = {};
        TEST_ASSERT_EQUAL_UINT32(sizeof(encoded), Encoders::EncodedTimeValBufferSize(&timeVal));
        Encoders::EncodeTimeVal(&timeVal, encoded);
        return (reinterpret_cast<struct timeval *>(WiFiRequestHandler::GetSocketOptionValue(SO_RCVTIMEO, encoded, sizeof(encoded), length, errorNumber)));
    }

    /**
     * @brief The longest timeout, in seconds, that SetSockOpt passes to lwIP.
     */
    static constexpr uint32_t MAXIMUM_TIMEOUT_SECONDS = 2147482;
};

/**
 * @brief Check that a receive timeout is refused with EDOM.
 *
 * @param seconds TvSec to send.
 * @param microseconds TvUsec to send.
 */
static void CheckTimeoutRefused(const uint32_t seconds, const uint32_t microseconds)
{
    socklen_t length = 1;
    int errorNumber = ENOPROTOOPT;
    struct timeval *value = TestWiFiRequestValidation::ReceiveTimeout(seconds, microseconds, &length, &errorNumber);
    TEST_ASSERT_NULL_MESSAGE(value, "An out of range timeout was passed to lwIP.");
    TEST_ASSERT_EQUAL(0, length);
    TEST_ASSERT_EQUAL(EDOM, errorNumber);
}

TEST_CASE("SetAntenna with no payload is refused", CLASS_OF_TESTS)
{
    Message *response = TestWiFiRequestValidation::RequestWithNoPayload(WiFiFunction::SetAntenna);
    TEST_ASSERT_NOT_NULL(response);
    TEST_ASSERT_EQUAL(StatusCodes::InvalidRequest, response->StatusCode);
    TEST_ASSERT_EQUAL(MessageTypes::Response, response->MessageType);
    Message::DeleteMessage(response);
}

TEST_CASE("DisconnectFromAccessPoint with no payload is refused", CLASS_OF_TESTS)
{
    Message *response = TestWiFiRequestValidation::RequestWithNoPayload(WiFiFunction::DisconnectFromAccessPoint);
    TEST_ASSERT_NOT_NULL(response);
    TEST_ASSERT_EQUAL(StatusCodes::InvalidRequest, response->StatusCode);
    TEST_ASSERT_EQUAL(MessageTypes::Response, response->MessageType);
    Message::DeleteMessage(response);
}

TEST_CASE("A scan reports no more access points than fit in one message", CLASS_OF_TESTS)
{
    const uint16_t maximum = TestWiFiRequestValidation::MaximumAccessPoints();

    TEST_ASSERT_EQUAL(0, TestWiFiRequestValidation::Limit(0));
    TEST_ASSERT_EQUAL(1, TestWiFiRequestValidation::Limit(1));
    TEST_ASSERT_EQUAL(maximum, TestWiFiRequestValidation::Limit(maximum));
    TEST_ASSERT_EQUAL_MESSAGE(maximum, TestWiFiRequestValidation::Limit(maximum + 1), "A scan reported more access points than the limit.");
    TEST_ASSERT_EQUAL(maximum, TestWiFiRequestValidation::Limit(UINT16_MAX));

    //
    //  The limit is the largest count whose list fits in a message: the list is an 8 byte header and
    //  then one record for each access point.
    //
    Esp32Messaging::AccessPointList list = {};
    Esp32Messaging::AccessPoint accessPoint = {};
    const uint32_t recordSize = Encoders::EncodedAccessPointBufferSize(&accessPoint);

    list.AccessPointsLength = recordSize * maximum;
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(Message::MAXIMUM_PAYLOAD_LENGTH, Encoders::EncodedAccessPointListBufferSize(&list));
    list.AccessPointsLength = recordSize * (maximum + 1);
    TEST_ASSERT_GREATER_THAN_UINT32(Message::MAXIMUM_PAYLOAD_LENGTH, Encoders::EncodedAccessPointListBufferSize(&list));
}

TEST_CASE("A socket timeout within range is passed to lwIP", CLASS_OF_TESTS)
{
    socklen_t length = 0;
    int errorNumber = ENOPROTOOPT;
    struct timeval *value = TestWiFiRequestValidation::ReceiveTimeout(TestWiFiRequestValidation::MAXIMUM_TIMEOUT_SECONDS, 999999, &length, &errorNumber);
    TEST_ASSERT_NOT_NULL(value);
    TEST_ASSERT_EQUAL(sizeof(struct timeval), length);
    TEST_ASSERT_EQUAL(TestWiFiRequestValidation::MAXIMUM_TIMEOUT_SECONDS, value->tv_sec);
    TEST_ASSERT_EQUAL(999999, value->tv_usec);
    TEST_ASSERT_EQUAL_MESSAGE(ENOPROTOOPT, errorNumber, "An accepted timeout changed the errno.");
    Utils::DeleteAndNullifyPointer(value);
}

TEST_CASE("A socket timeout with a second or more of microseconds is refused", CLASS_OF_TESTS)
{
    CheckTimeoutRefused(1, 1000000);
    CheckTimeoutRefused(0, 0x80000000U);
    CheckTimeoutRefused(0, UINT32_MAX);
}

TEST_CASE("A socket timeout too long for lwIP is refused", CLASS_OF_TESTS)
{
    CheckTimeoutRefused(TestWiFiRequestValidation::MAXIMUM_TIMEOUT_SECONDS + 1, 0);
    CheckTimeoutRefused(UINT32_MAX, 0);
}

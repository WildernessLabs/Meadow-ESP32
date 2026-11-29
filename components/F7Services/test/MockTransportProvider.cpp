/*
 *  MockTransportProvider.cpp
 *
 *  Mock up of the TransportProvider for unit testing.
 */

#include "MockTransportProvider.hpp"

/**
 *  @brief Name of this component / task.
 */
const char *MockTransportProvider::COMPONENT_NAME = "MockTransportProvider";

/**
 *  @brief Default constructor for the Mock transport provider.
 */
MockTransportProvider::MockTransportProvider() = default;

/**
 *  @brief Get the next message waiting to be sent to the STM32.
 *
 *  @return Pointer to the message, which the caller owns, or nullptr if the queue is empty.
 */
Message *MockTransportProvider::GetOutboundMessage()
{
    return (TransportProviderBase::GetOutboundMessage());
}

/**
 * @file SpiTransportProvider.cpp
 * @author Mark Stevens
 * @brief Hardware transport provider for messages between the ESP32 and the STM32 using the SPI interface.
 * @date 2019-03-15
 *
 * @copyright Copyright (c) 2019 Wilderness Labs
 */

#include "sdkconfig.h"

#include <cstring>
#include <utility>

#include "esp_heap_caps.h"

#include "esp_attr.h"

#include "SpiTransportProvider.hpp"
#include "Metrics.hpp"
#include "Profile.hpp"
#include "Esp32Messaging.hpp"
#include "Encoders.hpp"
#include "Globals.hpp"
#include "Utils.hpp"
#include "Logging.hpp"
#include "Exceptions/MultipleInstancesException.hpp"

/*
 * ----------------------------------------------------------------------------
 *
 *               Initialise class level static variables.
 *
 * ----------------------------------------------------------------------------
 */

/**
 *  @brief Name of this component / task.
 */
const char *SpiTransportProvider::COMPONENT_NAME = "SPI";

/**
 *  @brief Default state is that the class has not been fully constructed
 *  and so there is no current instance.
 */
SpiTransportProvider *SpiTransportProvider::_spiInstance = nullptr;

/**
 *  @brief Initial state of the system is Invalid.  The constructor will set
 *  up the SPI interface and then move the state to one where we can
 *  receive data.
 */
SpiTransportProvider::SpiStates SpiTransportProvider::_currentState = Invalid;

/**
 *  @brief A transaction to use when none can be allocated (issue #232).
 *
 *  A transaction only points at the provider's own two buffers, so one made here is as good as one from the
 *  heap.  CreateSpiTransaction returns it when the heap has none to give, because the task loop queues whatever
 *  it is given and a null transaction resets the board.  There is only one transaction in use at a time, so one is
 *  enough, and DeleteTransaction does not free it.
 */
spi_slave_transaction_t SpiTransportProvider::_fallbackTransaction = {};

TaskHandle_t SpiTransportProvider::_synchronisationTaskHandle = nullptr;

/**
 *  Buffers will be allocated as needed and so they are initially null.
 */
uint8_t *SpiTransportProvider::_rxBuffer = nullptr;
uint8_t *SpiTransportProvider::_txBuffer = nullptr;
uint32_t SpiTransportProvider::_headerFrameSize = 0;

/*
 * ---------------------------------------------------------------------------
 *
 *                     Constructors and destructor
 *
 * ---------------------------------------------------------------------------
 */

/**
 *  @brief Default constructor for the SPI transport provider.
 */
SpiTransportProvider::SpiTransportProvider()
{
    if (_spiInstance)
    {
        throw MultipleInstancesException();
    }
    SendControlMessageToStm32(ControlMessageType::Reset);
    /*
     *  Should only get here if this is the first instance.
     */
    _spiInstance = this;

    /*
     *  Configure the pull-ups on the SPI pins.
     */
    gpio_set_pull_mode(Gpio::MOSI_PIN, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(Gpio::CLOCK_PIN, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(Gpio::CHIP_SELECT_PIN, GPIO_PULLUP_ONLY);

    /*
     *  Configure the chip select pin for the SPI bus to allow interrupts.
     */
    gpio_config_t chipSelectConfiguration;
    chipSelectConfiguration.intr_type = GPIO_INTR_DISABLE;
    chipSelectConfiguration.mode = GPIO_MODE_INPUT;
    chipSelectConfiguration.pull_down_en = GPIO_PULLDOWN_DISABLE;
    chipSelectConfiguration.pull_up_en = GPIO_PULLUP_DISABLE;
    chipSelectConfiguration.pin_bit_mask = (1ULL << static_cast<uint32_t>(Gpio::CHIP_SELECT_PIN));
    gpio_config(&chipSelectConfiguration);

    /*
     *  Setup the SPI bus.
     */
    spi_bus_config_t spiBusConfiguration = {};
    spiBusConfiguration.mosi_io_num = Gpio::MOSI_PIN;
    spiBusConfiguration.miso_io_num = Gpio::MISO_PIN;
    spiBusConfiguration.sclk_io_num = Gpio::CLOCK_PIN;
    spiBusConfiguration.quadhd_io_num = -1;
    spiBusConfiguration.quadwp_io_num = -1;
    spiBusConfiguration.max_transfer_sz = 0;
    spiBusConfiguration.flags = SPICOMMON_BUSFLAG_SLAVE;
    spiBusConfiguration.intr_flags = 0;
    spiBusConfiguration.isr_cpu_id = ESP_INTR_CPU_AFFINITY_AUTO;
    spiBusConfiguration.data4_io_num = -1;
    spiBusConfiguration.data5_io_num = -1;
    spiBusConfiguration.data6_io_num = -1;
    spiBusConfiguration.data7_io_num = -1;
    /*
     *  Configuration for the SPI slave interface.
     */
    spi_slave_interface_config_t slaveConfiguration = {};
    slaveConfiguration.mode = 3;
    slaveConfiguration.spics_io_num = Gpio::CHIP_SELECT_PIN;
    slaveConfiguration.queue_size = 3;
    slaveConfiguration.flags = 0;
    slaveConfiguration.post_trans_cb = SpiPostTransmissionCallback;
    slaveConfiguration.post_setup_cb = SpiPostSetupCallback;

    //
    //  The post setup callback gives this semaphore, so it exists before the callback is registered.
    //
    _synchronisationSemaphore = Utils::RequireCreated(xSemaphoreCreateBinary(), "the SPI synchronisation semaphore");

    //
    //  Without the SPI bus there is no link to the STM32, so this is a start-up failure with nothing
    //  to recover to.  ESP_ERROR_CHECK is kept, and resets the board (issue #248).
    //
    //  The ESP32 keeps DMA channel 1.  Chips with GDMA, such as the ESP32-S3 of the emulator
    //  build, take only SPI_DMA_CH_AUTO and reject a channel number.
    //
#if CONFIG_IDF_TARGET_ESP32
    const spi_dma_chan_t dmaChannel = SPI_DMA_CH1;
#else
    const spi_dma_chan_t dmaChannel = SPI_DMA_CH_AUTO;
#endif
    ESP_ERROR_CHECK(spi_slave_initialize(SPI3_HOST, &spiBusConfiguration, &slaveConfiguration, dmaChannel));

    /*
     *  The initial state is to wait for a message header to be sent by the STM32.
     *
     *  The _rxBuffer and _txBuffer are permanently allocated
     *  as they will be frequently used for header and transport packets.
     */
    _headerFrameSize = Encoders::CalculateSpiBufferSize(Message::HEADER_SIZE);
    TRACE_MESSAGE("Header frame size: %" PRIu32, _headerFrameSize);
    _txBuffer = static_cast<uint8_t *>(heap_caps_calloc(Message::MAXIMUM_SPI_FRAME_SIZE, 1, MALLOC_CAP_DMA));
    _rxBuffer = static_cast<uint8_t *>(heap_caps_calloc(Message::MAXIMUM_SPI_FRAME_SIZE, 1, MALLOC_CAP_DMA));
    //
    //  Every SPI transaction uses these two buffers, so the link cannot run without them.
    //  Fail here, the same way as spi_slave_initialize above, rather than on the first
    //  transaction.
    //
    if ((_txBuffer == nullptr) || (_rxBuffer == nullptr))
    {
        ERROR_MESSAGE("Cannot allocate the %" PRIu16 " byte SPI DMA buffers.", Message::MAXIMUM_SPI_FRAME_SIZE);
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
    ClearTransmitAndReceiveBuffers();

    /*
     *  Set the state machine to be ready to receive messages.
     */
    _currentState = WaitingForPacket;

    /*
     *  Set up the task and that will process the SPI messages.
     */
    Utils::RequireTaskCreated(xTaskCreate(SynchronisationTask, "SPISyncTask", SYNCHRONISATION_TASK_STACK_SIZE, this, PRIORITY_SPI_SYNCHRONISATION_TASK, &SpiTransportProvider::_synchronisationTaskHandle), "the SPI synchronisation task");

    /*
     *  Set up the task and that will process the SPI messages.
     */
    Utils::RequireTaskCreated(xTaskCreate(Task, COMPONENT_NAME, SPI_TASK_STACK_SIZE, this, PRIORITY_SPI_TASK, &SpiTransportProvider::_transportProviderTaskHandle), "the SPI task");

    SendControlMessageToStm32(ControlMessageType::Ready);
}

/**
 *  @brief Default destructor for the SPI transport provider.
 */
SpiTransportProvider::~SpiTransportProvider()
{
    spi_slave_free(SPI3_HOST);
    if (_rxBuffer)
    {
        Utils::DeleteAndNullifyPointer(_rxBuffer);
    }
    if (_txBuffer)
    {
        Utils::DeleteAndNullifyPointer(_txBuffer);
    }
    if (_incomingMessage)
    {
        Message::DeleteMessage(_incomingMessage);
    }
    if (_outboundMessage)
    {
        Message::DeleteMessage(_outboundMessage);
    }
    _currentState = Invalid;

    //
    //  Production creates this object once and never destroys it, so this only matters to
    //  the tests.  The constructor rejects a second instance by throwing and nothing
    //  catches that, so an object that is discarded has to hand the guard back or the
    //  next construction aborts the board.
    //
    _spiInstance = nullptr;
}

/*
 * ----------------------------------------------------------------------------
 *
 *                      Getters and setters
 *
 * ----------------------------------------------------------------------------
 */

/* ---------------------------------------------------------------------------
 *
 *                              Methods
 *
 * ---------------------------------------------------------------------------
 */

/**
 *  @brief Convert a state into a meaningful message for debugging.
 *
 *  @param state
 *      State to be decoded.
 *
 *  @returns
 *      Text representation of an SpiState.
 */
const char *SpiTransportProvider::SpiStateString(SpiTransportProvider::SpiStates state)
{
    const char *stateString = nullptr;

    switch (state)
    {
        case Invalid:
            stateString = "Invalid";
            break;
        case WaitingForPacket:
            stateString = "WaitingForPacket";
            break;
        case AcknowledgingPacket:
            stateString = "AcknowledgingPacket";
            break;
        case SendingPacketDetails:
            stateString = "SendingPacketDetails";
            break;
        case SendingPacket:
            stateString = "SendingPacket";
            break;
        case WaitingForPacketAcknowledgement:
            stateString = "WaitingForPacketAcknowledgement";
            break;
        default:
            stateString = "Unknown";
            break;
    }
    return (stateString);
}

/**
 *  @brief Clear the transaction receive and transmit buffers.
 *
 *  Note that it is assumed that the receive and transmit buffers are the same size.
 *
 */
void SpiTransportProvider::ClearTransmitAndReceiveBuffers()
{
    memset(_rxBuffer, 0, Message::MAXIMUM_SPI_FRAME_SIZE);
    memset(_txBuffer, 0, Message::MAXIMUM_SPI_FRAME_SIZE);
}

/**
 *  @brief Create a new acknowledgement transaction (ACK or NAK) ready to transmit to the STM32.
 *
 *  The transaction is allocated on the heap, or is the provider's fallback one if the heap has none to give,
 *  so the result is never null.  It must be released with DeleteTransaction.
 *  It points at the provider's own _txBuffer and _rxBuffer, which DeleteTransaction does
 *  not free.
 *
 *  The transaction holds nothing from message or from the copy made of it here, so the
 *  copy can be deleted as soon as the transaction exists (issue #235).
 *  CreateSpiTransaction encodes every header field by value into _txBuffer.  The copy
 *  carries no payload, so nothing is copied from a payload either.
 *
 *  @param message
 *      Message to acknowledge.
 *
 *  @param code
 *      Status code to return.
 *
 *  @param messageType
 *      Type of message to return.
 *
 *  @return pointer to spi_slave_transaction_t object
 *      This is the transaction that is returned by the ESP-IDF.
 */
spi_slave_transaction_t *SpiTransportProvider::CreateAcknowledgementTransaction(const Message *message, StatusCodes::StatusCodes code, uint8_t messageType)
{
    TRACE_MESSAGE("CreateAcknowledgementTransaction: Enter");

    TRACE_MESSAGE("Message type: 0x%02" PRIx8, messageType);
    //
    //  The acknowledgement is encoded into _txBuffer by value, so it need not live on the heap, where an
    //  allocation can fail.  It has the identity of the message it acknowledges and no payload (issue #232).
    //
    Message acknowledgement;
    memset(static_cast<void *>(&acknowledgement), 0, sizeof(acknowledgement));
    acknowledgement.MessageType = messageType;
    acknowledgement.Interface = message->Interface;
    acknowledgement.Function = message->Function;
    acknowledgement.StatusCode = static_cast<uint32_t>(code);
    acknowledgement.MessageID = message->MessageID;
    spi_slave_transaction_t *transaction = CreateSpiTransaction(&acknowledgement);

    TRACE_MESSAGE("CreateAcknowledgementTransaction: Exit");
    return (transaction);
}

/**
 *  @brief Create a transaction that sends an acknowledgement that is not for a particular message.
 *
 *  This is the answer to a frame that was not a usable message: a bad CRC, a header that is too short,
 *  or a message the machine does not expect.  It carries the transport interface and no identity, and
 *  no storage is allocated for it (issue #232).
 *
 *  @param code
 *      Status code to return.
 *
 *  @param messageType
 *      Type of message to return, an Ack or a Nak.
 *
 *  @return pointer to spi_slave_transaction_t object
 *      The transaction, never nullptr.
 */
spi_slave_transaction_t *SpiTransportProvider::CreateTransportAcknowledgement(StatusCodes::StatusCodes code, uint8_t messageType)
{
    Message acknowledgement;
    memset(static_cast<void *>(&acknowledgement), 0, sizeof(acknowledgement));
    acknowledgement.MessageType = messageType;
    acknowledgement.Interface = Esp32Interfaces::Transport;
    acknowledgement.StatusCode = static_cast<uint32_t>(code);
    return (CreateSpiTransaction(&acknowledgement));
}

/**
 *  @brief Create a new SPI transaction.
 *
 *  The transaction is allocated on the heap and must be released with DeleteTransaction.
 *  Its buffers are the provider's own _txBuffer and _rxBuffer, which are cleared first.
 *  message is encoded into _txBuffer by value, so the transaction keeps no pointer into
 *  message and message may be deleted once this returns.
 *
 *  @param message
 *      Message to send, this can be set to nullptr.  If this parameter is not nullptr
 *      then the Tx buffer will contain an encoded version of the message ready for
 *      transmission to the STM32.
 *
 *  @return pointer to spi_slave_transaction_t object
 *      This is the transaction that is returned by the ESP-IDF.
 */
spi_slave_transaction_t *SpiTransportProvider::CreateSpiTransaction(const Message *message)
{
    TRACE_MESSAGE("CreateSpiTransaction: Enter");
    auto *transaction = static_cast<spi_slave_transaction_t *>(pvPortMalloc(sizeof(spi_slave_transaction_t)));
    if (transaction == nullptr)
    {
        ERROR_MESSAGE("CreateSpiTransaction: Cannot allocate a transaction, using the fallback one.");
        transaction = &_fallbackTransaction;
    }

    memset(transaction, 0, sizeof(spi_slave_transaction_t));
    ClearTransmitAndReceiveBuffers();
    if ((message != nullptr) && !Encoders::EncodeMessage(message, _txBuffer, Message::MAXIMUM_SPI_FRAME_SIZE, false))
    {
        ERROR_MESSAGE("CreateSpiTransaction: the message could not be encoded; sending an empty frame.");
    }
    transaction->rx_buffer = _rxBuffer;
    transaction->tx_buffer = _txBuffer;
    transaction->length = Message::MAXIMUM_SPI_FRAME_SIZE * 8;

    TRACE_MESSAGE("CreateSpiTransaction: Exit");
    return (transaction);
}

/**
 *  @brief Update the packet information in the message to prepare the message for the next transmission.
 *
 *  This method takes the existing packet information and updates the offset and length fields ready for the
 *  next packet.
 *
 *  Hint - set both the PacketOffset and PacketLength to 0 to calculate the correct starting values for the first packet.
 */
void SpiTransportProvider::UpdatePacketInformation(Message *message)
{
    TRACE_MESSAGE("%s: Enter", __func__);

    TRACE_MESSAGE("Initial offset %" PRIu16 ", length %" PRIu16, message->PacketOffset, message->PacketLength);
    message->PacketOffset += message->PacketLength;
    const uint32_t amountRemaining = (message->PayloadLength > message->PacketOffset) ? (message->PayloadLength - message->PacketOffset) : 0;
    if (amountRemaining <= Message::MAXIMUM_PACKET_SIZE)
    {
        message->PacketLength = amountRemaining;
    }
    else
    {
        message->PacketLength = Message::MAXIMUM_PACKET_SIZE;
    }
    TRACE_MESSAGE("New offset %" PRIu16 ", length %" PRIu16, message->PacketOffset, message->PacketLength);

    TRACE_MESSAGE("%s: Exit", __func__);
}

/**
 *  @brief Release any storage associated with the SPI header transaction.
 *
 *  It is important that the storage used for the rx_buffer and tx_buffer(s) is only released if it is not
 *  the _rxBuffer and the _txBuffer as these two buffers are used frequently so they need to remain in place.
 *
 *  @param transaction
 *      Pointer to the transaction (on the heap), taken by reference so the
 *      caller's pointer is nullified along with the storage it points to.
 */
void SpiTransportProvider::DeleteTransaction(spi_slave_transaction_t *&transaction)
{
    TRACE_MESSAGE("DeleteTransaction: Enter");
    if (transaction == &_fallbackTransaction)
    {
        //
        //  Not allocated, so not freed.  It points at the provider's own buffers.
        //
        transaction = nullptr;
    }
    if (transaction)
    {
        if (transaction->rx_buffer && (transaction->rx_buffer != _rxBuffer))
        {
            heap_caps_free(transaction->rx_buffer);
        }
        if (transaction->tx_buffer && (transaction->tx_buffer != _txBuffer))
        {
            heap_caps_free(const_cast<void *>(transaction->tx_buffer));
        }
        Utils::DeleteAndNullifyPointer(transaction);
    }
    TRACE_MESSAGE("DeleteTransaction: Exit");
}

/**
 *  @brief SPI Post Transmission callback
 *
 *  This method is called when the STM32 has ended the SPI transmission.
 *  This is intentionally a no-op.
 *
 *  @param transaction
 *      spi_slave_transaction_t structure containing information about the
 *      SPI transaction that has just completed.
 */
void SpiTransportProvider::SpiPostTransmissionCallback(spi_slave_transaction_t *transaction)
{
}

/**
 *  @brief SPI Post setup callback.
 *
 *  This method is called when the SPI interface has been setup and is
 *  ready to send / receive data.
 *
 *  @param transaction
 *      spi_slave_transaction_t structure containing information about the
 *      SPI transaction that has just completed.
 */
void IRAM_ATTR SpiTransportProvider::SpiPostSetupCallback(spi_slave_transaction_t *transaction)
{
    //
    //  This runs in the SPI interrupt, which with CONFIG_SPI_SLAVE_ISR_IN_IRAM can run while flash
    //  is being written, so everything it calls has to be in IRAM too (issue #269).  Nothing is
    //  queued with the driver until the SPI task asks, so this should not run before the task and
    //  the semaphore exist, but notifying a task that does not exist asserts, so check rather than
    //  rely on that.
    //
    SpiTransportProvider * const instance = _spiInstance;
    const TaskHandle_t taskHandle = _transportProviderTaskHandle;
    if ((instance == nullptr) || (taskHandle == nullptr) || (instance->_synchronisationSemaphore == nullptr))
    {
        return;
    }

    BaseType_t higherPriorityTaskWoken = pdFALSE;
    if (instance->GetControlSignalMessage() == TransportProviderBase::ControlMessageType::Ready)
    {
        instance->SetControlSignalMessage(TransportProviderBase::ControlMessageType::SpiInterfaceReady);
        instance->SetControlSignalDelay(portMAX_DELAY);
    }
    xTaskNotifyFromISR(taskHandle, TransportProviderBase::STM32_INTERRUPT_NOTIFICATION_BIT, eSetBits, &higherPriorityTaskWoken);
    xSemaphoreGiveFromISR(instance->_synchronisationSemaphore, &higherPriorityTaskWoken);
    portYIELD_FROM_ISR(higherPriorityTaskWoken);
}

/**
 *  @brief Setup the SPI transport provider.
 *
 *  @param messageDispatcher
 *      MessageDispatcher object used to send messages from the SPI
 *      interface through to the interfaces on the ESP32.
 */
void SpiTransportProvider::Setup(MessageDispatcher *messageDispatcher)
{
    TRACE_MESSAGE("Setup: Enter");
    TransportProviderBase::Setup(messageDispatcher);
    TRACE_MESSAGE("Setup: Exit");
}

/**
 *  @brief Process the transport message and prepare the next transaction and
 *  change to the appropriate state.
 *
 *  @param request
 *      Inbound request from the STM32.
 *
 *  @returns
 *      Pointer to a new transaction.
 */
spi_slave_transaction_t *SpiTransportProvider::ProcessTransportMessage(const Message *request)
{
    TRACE_MESSAGE("ProcessTransportMessage: Enter");
    spi_slave_transaction_t *newTransaction = nullptr;
    Message response;
    if (request->Function == TransportFunction::SendResponse)
    {
        //
        //  This is encoded into _txBuffer by value, so it lives on the stack and cannot fail to allocate.
        //
        memset(static_cast<void *>(&response), 0, sizeof(response));
        response.MessageType = MessageTypes::Transport | MessageTypes::Ack;
        response.Interface = Esp32Interfaces::Transport;
        response.Function = TransportFunction::SendResponse;
        response.StatusCode = StatusCodes::CompletedOk;
        response.MessageID = request->MessageID;
        _outboundMessage = (OutboundMessageQueueLength() > 0) ? GetOutboundMessage() : nullptr;
        if (_outboundMessage == nullptr)
        {
            //
            //  There is nothing to send, but the STM32 does not stop at the details: whatever their status it
            //  goes on to read a packet and to acknowledge it.  So it is given a packet that has no payload and
            //  says there is nothing waiting, and the exchange ends as any other does (issue #631).
            //
            response.StatusCode = StatusCodes::NoMessagesWaiting;
            _outboundMessage = Message::CreateOnHeap(response.MessageType, response.Interface, response.Function, StatusCodes::NoMessagesWaiting, request->MessageID, nullptr, 0);
        }
        if (_outboundMessage != nullptr)
        {
            _outboundMessage->PacketOffset = 0; // Initial state for the packet.
            _outboundMessage->PacketLength = 0;

            TRACE_MESSAGE("%s", "");
            TRACE_MESSAGE("Preparing to send message:");
            Logging::DumpMessage(COMPONENT_NAME, _outboundMessage);
            TRACE_MESSAGE("%s", "");

            response.PayloadLength = _outboundMessage->PayloadLength;
            _currentState = SendingPacketDetails;
        }
        else
        {
            //
            //  No memory for the packet, so the details are all there is to send.  They are sent as an
            //  acknowledgement is, after which the machine waits for a packet.
            //
            _currentState = AcknowledgingPacket;
        }
        newTransaction = CreateSpiTransaction(nullptr);
        if (!Encoders::EncodeMessage(&response, _txBuffer, Message::MAXIMUM_SPI_FRAME_SIZE, true))
        {
            ERROR_MESSAGE("ProcessTransportMessage: the response could not be encoded; sending an empty frame.");
        }
    }
    else
    {
        //
        //  Say so to the STM32, as for any other message this does not expect.  The state is already
        //  AcknowledgingPacket, so the next transaction takes the negative acknowledgement and then
        //  waits for a packet (issue #232).
        //
        ERROR_MESSAGE("ProcessTransportMessage: Transport function %" PRIu32 " not recognised.", request->Function);
        newTransaction = CreateTransportAcknowledgement(StatusCodes::UnexpectedData, MessageTypes::Nak);
    }
    TRACE_MESSAGE("ProcessTransportMessage: Exit");
    return (newTransaction);
}

/**
 *  @brief Process the newly received packet of data and return transaction to be used as the response.
 *
 *  @param packet
 *      Packet of data that has just been received.
 */
spi_slave_transaction_t *SpiTransportProvider::ProcessInboundPacket(Message *packet)
{
    TRACE_MESSAGE("ProcessInboundPacket: Enter");

    spi_slave_transaction_t *result;
    StatusCodes::StatusCodes responseCode = StatusCodes::CompletedOk; //  We will assume success as this is what will happen most of the time.
    uint8_t messageType = MessageTypes::Ack;
    bool deletePacket;
    bool queuePacket;
    if (_incomingMessage)
    {
        TRACE_MESSAGE("Top up packet received, offset %" PRIu16 " bytes, length %" PRIu16 " bytes", packet->PacketOffset, packet->PacketLength);
        if (_incomingMessage->MessageID == packet->MessageID)
        {
            TRACE_MESSAGE("Packet matches incoming packet");
            if (std::cmp_less_equal(packet->PacketOffset + packet->PacketLength, _incomingMessage->PayloadLength))
            {
                TRACE_MESSAGE("Copying data.");
                memcpy(static_cast<void *>(_incomingMessage->Payload + packet->PacketOffset), static_cast<const void *>(packet->Payload), packet->PacketLength);
                if (std::cmp_equal(packet->PacketOffset + packet->PacketLength, _incomingMessage->PayloadLength))
                {
                    TRACE_MESSAGE("Full message received, sending to queue.");
                    //
                    //  We have received the last packet in the message so hand it over to the system for processing.
                    //
                    _messageDispatcher->QueueMessageForEsp32(_incomingMessage);
                    _incomingMessage = nullptr;
                }
            }
            else
            {
                messageType = MessageTypes::Nak;
                responseCode = StatusCodes::InvalidPacket;
                Message::DeleteMessage(_incomingMessage);
            }
        }
        else
        {
            responseCode = StatusCodes::InvalidPacket;
            messageType = MessageTypes::Nak;
            Message::DeleteMessage(_incomingMessage);
        }
        queuePacket = false;
        deletePacket = true;
    }
    else
    {
        if (packet->PacketLength == packet->PayloadLength)
        {
            //
            //  If packet length and payload length are the same then we have a simple message and we just hand it
            //  over to the system for processing.
            //
            queuePacket = true;
            deletePacket = false;
        }
        else
        {
            //
            //  We are expecting a multi-packet message and this is the first packet.  This means that the payload memory
            //  represents the size of the packet and not the final payload.  We must therefore create a new buffer large
            //  enough to hold the full payload, copy the packet into the new buffer, release the current payload buffer
            //  and replace it with the new, larger, buffer.
            //
            TRACE_MESSAGE("First packet in a multipacket message, expecting %" PRIu32 " bytes, received %" PRIu16 " bytes", packet->PayloadLength, packet->PacketLength);
            if ((packet->PacketLength > packet->PayloadLength) || (packet->PayloadLength > Message::MAXIMUM_PAYLOAD_LENGTH))
            {
                //
                //  PacketLength exceeding PayloadLength would overrun the reassembly buffer
                //  below, and a PayloadLength past the protocol maximum is never legitimate;
                //  either is a malformed or half-initialised STM32 frame.
                //
                messageType = MessageTypes::Nak;
                responseCode = StatusCodes::InvalidPacket;
                queuePacket = false;
                deletePacket = true;
            }
            else
            {
                auto *payloadBuffer = static_cast<uint8_t *>(pvPortMalloc(packet->PayloadLength));
                if (payloadBuffer == nullptr)
                {
                    messageType = MessageTypes::Nak;
                    responseCode = StatusCodes::EspOutOfMemory;
                    queuePacket = false;
                    deletePacket = true;
                }
                else
                {
                    memcpy(static_cast<void *>(payloadBuffer), static_cast<const void *>(packet->Payload), packet->PacketLength);
                    Utils::DeleteAndNullifyPointer(packet->Payload);
                    packet->Payload = payloadBuffer;
                    _incomingMessage = packet;
                    //
                    //  We don't want to queue the message (packet) as we are expecting more data.
                    //
                    queuePacket = false;
                    deletePacket = false;
                }
            }
        }
    }
    result = CreateAcknowledgementTransaction(packet, responseCode, messageType);
    if (deletePacket)
    {
        Message::DeleteMessage(packet);
    }
    if (queuePacket)
    {
        _messageDispatcher->QueueMessageForEsp32(packet);
    }

    TRACE_MESSAGE("ProcessInboundPacket: Exit");

    return (result);
}

/**
 *  @brief The STM32 has sent a request (message to the ESP32) so work out what is the appropriate next action.
 *
 *  @param transaction
 *      Current SPI transaction used to get data from the STM32.
 *
 *  @returns
 *      New SPI transaction.
 */
spi_slave_transaction_t *SpiTransportProvider::PacketReceived(spi_slave_transaction_t *transaction)
{
    TRACE_MESSAGE("InboundMessageReceived: Entering method");

    uint32_t dataSize = transaction->trans_len / 8;
    TRACE_MESSAGE("InboundMessageReceived: Received %" PRIu32 " bytes.", dataSize);
    TRACE_HEX_BUFFER(transaction->rx_buffer, dataSize);

    spi_slave_transaction_t *newTransaction = nullptr;
    _currentState = AcknowledgingPacket;
    StatusCodes::StatusCodes responseCode;
    uint8_t messageType;

    if (dataSize >= _headerFrameSize)
    {
        Message *incomingPacket = Encoders::ExtractMessage(static_cast<uint8_t *>(transaction->rx_buffer), dataSize, false);
        if (!incomingPacket) // nullptr indicates a CRC error.
        {
            ERROR_MESSAGE("InboundMessageReceived: CRC Error.");
            //
            //  If we are part way through a message then we abandon what we have on an error and
            //  the STM will requeue the message for later tranmission.
            //
            if (_incomingMessage)
            {
                Message::DeleteMessage(_incomingMessage);
            }
            responseCode = StatusCodes::CrcError;
            messageType = MessageTypes::Nak;
            newTransaction = CreateTransportAcknowledgement(responseCode, messageType);
        }
        else
        {
            switch (incomingPacket->MessageType)
            {
                case MessageTypes::Header:
                    newTransaction = ProcessInboundPacket(incomingPacket);
                    break;
                case MessageTypes::Transport:
                    newTransaction = ProcessTransportMessage(incomingPacket);
                    Message::DeleteMessage(incomingPacket);
                    break;
                default:
                    responseCode = StatusCodes::UnexpectedData;
                    messageType = MessageTypes::Nak;
                    Message::DeleteMessage(incomingPacket);
                    newTransaction = CreateTransportAcknowledgement(responseCode, messageType);
                    break;
            }
        }
    }
    else
    {
        responseCode = StatusCodes::InvalidHeader;
        messageType = MessageTypes::Nak;
        newTransaction = CreateTransportAcknowledgement(responseCode, messageType);
    }
    DeleteTransaction(transaction);
    TRACE_MESSAGE("InboundMessageReceived: Exit");
    return (newTransaction);
}

/**
 *  @brief The inbound message has been acknowledged so clean up and go back to waiting for a message.
 *
 *  @param transaction
 *      Current SPI transaction used to get data from the STM32.
 *
 *  @returns
 *      New SPI transaction.
 */
spi_slave_transaction_t *SpiTransportProvider::PacketAcknowledged(spi_slave_transaction_t *transaction)
{
    TRACE_MESSAGE("PacketAcknowledged: Entering method");

    DeleteTransaction(transaction);
    spi_slave_transaction_t *newTransaction = CreateSpiTransaction(nullptr);
    Message::DeleteMessage(_outboundMessage);
    _currentState = WaitingForPacket;

    TRACE_MESSAGE("PacketAcknowledged: Exit");
    return (newTransaction);
}

/**
 *  @brief Put the outbound message in the Tx buffer in case the STM32 wants to pick it up.
 *
 *  @param transaction
 *      Current SPI transaction used to get data from the STM32.
 *
 *  @returns
 *      SPI transaction created to receive the message acknowledgement.
 */
spi_slave_transaction_t *SpiTransportProvider::PacketDetailsSent(spi_slave_transaction_t *transaction)
{
    TRACE_MESSAGE("PacketDetailsSent: Enter");
    DeleteTransaction(transaction);
    spi_slave_transaction_t *newTransaction;
    if (_outboundMessage)
    {
        TRACE_MESSAGE("Sending outbound message");
        UpdatePacketInformation(_outboundMessage);
        //
        //  CreateSpiTransaction clears the buffers and encodes the packet, so it is encoded
        //  here only once (issue #319).
        //
        newTransaction = CreateSpiTransaction(_outboundMessage);
        _currentState = SendingPacket;
    }
    else
    {
        //
        //  There is nothing to send, so the exchange is over.  Staying in this state would take every later
        //  frame for the end of the details and swallow every request (issue #631).
        //
        ERROR_MESSAGE("PacketDetailsSent: there is no outbound message to send, going back to WaitingForPacket.");
        newTransaction = CreateSpiTransaction(nullptr);
        _currentState = WaitingForPacket;
    }
    TRACE_MESSAGE("PacketDetailsSent: Exit");
    return (newTransaction);
}

/**
 *  @brief Message has been sent so wait for the acknowledgement from the STM32.
 *
 *  @param transaction
 *      SPI transaction that was used to get the message header acknowledgement.
 *
 *  @returns
 *      New SPI transaction that can be used to communicate with the STM32.
 *
 */
spi_slave_transaction_t *SpiTransportProvider::PacketSent(spi_slave_transaction_t *transaction)
{
    TRACE_MESSAGE("PacketSent: Enter");

    DeleteTransaction(transaction);
    spi_slave_transaction_t *newTransaction = nullptr;

    TRACE_MESSAGE("PacketSent: Preparing message transaction.");
    newTransaction = CreateSpiTransaction(_outboundMessage);
    _currentState = WaitingForPacketAcknowledgement;
    TRACE_MESSAGE("PacketSent: Exit");
    return (newTransaction);
}

/**
 *  @brief We have received an acknowledgement from the STM32 so work out if ACK / NAK and take appropriate action.
 *
 *  @param transaction
 *      Last SPI transaction that was executed.
 *
 *  @returns
 *      New SPI transaction with data.
 */
spi_slave_transaction_t *SpiTransportProvider::PacketAcknowledgementReceived(spi_slave_transaction_t *transaction)
{
    TRACE_MESSAGE("PacketAcknowledgementReceived: Enter");

    //
    //  The acknowledgement is decoded from the number of bytes the driver received, as an inbound message is, and
    //  not from the size of a header frame, which is only what the sender is expected to send.  The CRC covers
    //  the frame as it was sent, so it is checked over the frame as it was received (issue #321).
    //
    const uint32_t receivedLength = transaction->trans_len / 8;
    Message *incomingMessage = Encoders::ExtractMessage(static_cast<uint8_t *>(transaction->rx_buffer), receivedLength, true);
    DeleteTransaction(transaction);
    spi_slave_transaction_t *newTransaction = nullptr;
    //
    //  Assume that this is the last packet in the message so we prepare to process the next message
    //  unless the state is changed.
    //
    _currentState = WaitingForPacket;
    //
    //  The outbound message is the one being sent, and it is released when its last packet is acknowledged or
    //  when it goes back on the queue.  An acknowledgement that arrives when there is none, after the message has
    //  gone, has nothing to acknowledge.  It must not be passed to UpdatePacketInformation or put on the queue,
    //  where a null message would be taken off by the transport task and dereferenced (issue #233).
    //
    if (_outboundMessage == nullptr)
    {
        ERROR_MESSAGE("PacketAcknowledgementReceived: a %s arrived with no outbound message to acknowledge, ignoring it.", (incomingMessage == nullptr) ? "frame that cannot be decoded" : "message");
    }
    else
    {
        if (incomingMessage)
        {
            if (incomingMessage->MessageType == MessageTypes::Ack)
            {
                UpdatePacketInformation(_outboundMessage);
                if (_outboundMessage->PacketLength == 0)
                {
                    const uint32_t messageId = _outboundMessage->MessageID;
                    const bool isResponse = ((_outboundMessage->MessageType & MessageTypes::Response) != 0);
                    MetricHistogram latency = MetricHistogram::NumberOfHistograms;
                    if (isResponse && (_outboundMessage->ReceivedTime != 0) && Metrics::RequestLatencyFor(_outboundMessage->Interface, latency))
                    {
                        Metrics::Record(latency, static_cast<uint32_t>(esp_timer_get_time() - _outboundMessage->ReceivedTime));
                    }
                    Message::DeleteMessage(_outboundMessage);
                    Profile::Record(ProfileEvent::MessageAcknowledged, messageId);
                    if (isResponse)
                    {
                        Profile::MessageStop(messageId);
                    }
                    TRACE_MESSAGE("Final packet sent.");
                }
                else
                {
                    TRACE_MESSAGE("Preparing next packet.");
                    //
                    //  CreateSpiTransaction clears the buffers and encodes the packet (issue #319).
                    //
                    newTransaction = CreateSpiTransaction(_outboundMessage);
                    _currentState = SendingPacket;
                }
            }
            else
            {
                TRACE_MESSAGE("Message is not ACK %02" PRIx8, incomingMessage->MessageType);
                QueueMessageForStm32(_outboundMessage);
            }
        }
        else
        {
            TRACE_MESSAGE("Incoming message cannot be decoded.");
            QueueMessageForStm32(_outboundMessage);
        }
    }
    Message::DeleteMessage(incomingMessage);
    if (_currentState == WaitingForPacket)
    {
        _outboundMessage = nullptr;
        newTransaction = CreateSpiTransaction(nullptr);
    }

    TRACE_MESSAGE("PacketAcknowledgementReceived: Exit");
    return (newTransaction);
}

/**
 *  @brief Check to see if the message buffer contains any data.
 *
 *  A message cannot be all zeros as there must be non-zero bytes in the CRC.
 *
 *  @param buffer
 *      Pointer to a buffer of data.
 *
 *  @param bufferLength
 *      Number of bytes in the buffer.
 *
 *  @returns
 *      true if the message contains valid (i.e. non-zero bytes) data.
 *      false if the buffer is not a valid encoded message.
 */
bool SpiTransportProvider::MessageContainsData(const uint8_t *buffer, uint32_t bufferLength)
{
    bool result = false;
    for (uint32_t index = 0; index < bufferLength; index++)
    {
        if (buffer[index] != 0)
        {
            result = true;
            break;
        }
    }
    return (result);
}

/**
 *  @brief Check to see if the ESP32 is sending data.
 *
 *  @param state
 *      State to check.
 *
 *  @returns
 *      true if the state indicates that the ESP32 is sending data,
 *      false otherwise.
 */
bool SpiTransportProvider::SendingData()
{
    return ((_currentState == AcknowledgingPacket) || (_currentState == SendingPacketDetails) || (_currentState == SendingPacket));
}

/**
 *  @brief Start the SPI communication and with for a signal that we have messages to process.
 *  Process the incoming message and return a new transaction that can be used for the
 *  next stage in the process.
 *
 *  @param transaction
 *      Valid SPI transaction that can be used to communicate with the STM32.
 *
 *  @returns
 *      Newly setup SPI transaction that can be used in the next stage of the process.
 *
 */
spi_slave_transaction_t *SpiTransportProvider::ProcessMessages(spi_slave_transaction_t *transaction)
{
    uint32_t notificationBits = 0;

    TRACE_MESSAGE("ProcessMessages: Waiting for notification, current state: %s", SpiStateString(_currentState));
    //
    //  The transaction is always the same size and the wait is portMAX_DELAY, so neither this nor
    //  spi_slave_get_trans_result below can fail from anything the STM32 sends; a failure means the
    //  driver's own state is broken, which is not recoverable here.  ESP_ERROR_CHECK is kept
    //  (issue #248).
    //
    ESP_ERROR_CHECK(spi_slave_queue_trans(SPI3_HOST, transaction, portMAX_DELAY));
    //
    //  notificationBits is not examined because STM32_INTERRUPT_NOTIFICATION_BIT is the
    //  only bit this task is ever notified with (see SpiPostSetupCallback), so every
    //  wakeup here means the same thing.
    //
    //  The following line needs warnings turned off for ULONG_MAX which comes from the IDF.
    //
    // NOLINTNEXTLINE(readability-math-missing-parentheses)
    xTaskNotifyWait(0x00000000, ULONG_MAX, &notificationBits, portMAX_DELAY);

    //
    //  ESP-IDF documentation states that a call to spi_slave_get_trans_result
    //  is mandatory when spi_slave_queue_trans is used.
    //
    ESP_ERROR_CHECK(spi_slave_get_trans_result(SPI3_HOST, &transaction, portMAX_DELAY));
    Profile::Record(ProfileEvent::SpiTransaction, static_cast<uint32_t>(_currentState), transaction->trans_len / 8);
    Metrics::Increment(MetricCounter::SpiTransactions);
    ProfileSpan span(ProfileEvent::SpiProcess, ProfileEvent::SpiProcessDone, static_cast<uint32_t>(_currentState));
    return (HandleTransaction(transaction));
}

/**
 *  @brief Work out what a transaction that has just finished means in the current state, and prepare the next one.
 *
 *  Every path returns a valid transaction, because the task loop queues whatever this returns and a
 *  null transaction would reset the board.  A state this does not know is not left alone: the state machine
 *  is put back to a known state and the exchange is abandoned (issues #176 and #232).
 *
 *  @param transaction
 *      The transaction that has just finished.  Ownership passes to this method, which releases it.
 *
 *  @returns
 *      The transaction to queue next, never nullptr.
 */
spi_slave_transaction_t *SpiTransportProvider::HandleTransaction(spi_slave_transaction_t *transaction)
{
    spi_slave_transaction_t *newTransaction = nullptr;

    //
    //  Only the bytes the driver received are looked at.  length is the size of the transaction, which is always the
    //  whole frame, and trans_len is how much of it was clocked in.  PacketReceived uses trans_len for the same
    //  purpose (issue #320).
    //
    const uint32_t receivedLength = transaction->trans_len / 8;
    if (SendingData() || MessageContainsData(static_cast<uint8_t *>(transaction->rx_buffer), receivedLength))
    {
        switch (_currentState)
        {
            //
            //  STM sending requests.
            //
            case WaitingForPacket:
                newTransaction = PacketReceived(transaction);
                break;
            case AcknowledgingPacket:
                newTransaction = PacketAcknowledged(transaction);
                break;
            //
            //  STM asking for the result of a request or event data.
            //
            case SendingPacketDetails:
                newTransaction = PacketDetailsSent(transaction);
                break;
            case SendingPacket:
                newTransaction = PacketSent(transaction);
                break;
            case WaitingForPacketAcknowledgement:
                newTransaction = PacketAcknowledgementReceived(transaction);
                break;

            default:
                newTransaction = RecoverFromUnknownState(transaction);
                break;
        }
    }
    else
    {
        TRACE_MESSAGE("HandleTransaction: Empty buffer, discarding data and staying in state %s", SpiStateString(_currentState));
        newTransaction = transaction;
    }
    return (newTransaction);
}

/**
 *  @brief Put the state machine back in its starting state after finding it in a state it does not know.
 *
 *  Nothing says what the exchange was part way through, so whatever message was being received or sent
 *  is abandoned, and the STM32 is left to ask again.  The next transaction waits for a packet.
 *
 *  @param transaction
 *      The transaction that has just finished.  Released here.
 *
 *  @returns
 *      A transaction that waits for a packet.
 */
spi_slave_transaction_t *SpiTransportProvider::RecoverFromUnknownState(spi_slave_transaction_t *transaction)
{
    ERROR_MESSAGE("RecoverFromUnknownState: Unhandled state %d (%s), going back to WaitingForPacket and dropping the message in progress.", static_cast<int>(_currentState), SpiStateString(_currentState));
    DeleteTransaction(transaction);
    if (_incomingMessage != nullptr)
    {
        Message::DeleteMessage(_incomingMessage);
    }
    if (_outboundMessage != nullptr)
    {
        Message::DeleteMessage(_outboundMessage);
    }
    _currentState = WaitingForPacket;
    return (CreateSpiTransaction(nullptr));
}

/**
 *  @brief Process any messages for the controller.
 *
 *  The messages will be generated by the incoming SPI interface.
 *
 *  Note that this method is static in order to allow the C methods in
 *  FreeRTOS to call the method.
 *
 *  @param pvParameters
 *      Pointer to the instance of the request handler receiving the
 *      messages for dispatch through the instance specific handler.
 */
void SpiTransportProvider::Task(void *pvParameters)
{
    auto *sender = static_cast<SpiTransportProvider *>(pvParameters);

    //
    //  It is important to wait for the outbound message queue to be
    //  created before we try to process any messages.
    //
    while (!_outboundMessageQueueHandle)
    {
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }

    spi_slave_transaction_t *transaction = SpiTransportProvider::CreateSpiTransaction(nullptr);
    while (true)
    {
        TRACE_MESSAGE("%s", "");
        TRACE_MESSAGE("****************************** New State ******************************");
        TRACE_MESSAGE("%s", "");
        transaction = sender->ProcessMessages(transaction);
    }
    //
    //  We should only get here if the code in the while loop generates a fault.
    //  The documentation for FreeRTOS states that we should delete the task
    //  should we get here.
    //
    vTaskDelete(SpiTransportProvider::_transportProviderTaskHandle);
}

/**
 *  @brief Task to send control signals to the STM32.
 *
 *  There can sometimes be a problem with the synchronisation between the ESP32 and the
 *  STM32.  This arises due to the real-time nature of the startup process.  So the signal
 *  to the STM32 indicating the readiness of the ESP32 may be missed as the interrupt
 *  handler on the STM32 is not set up when the ESP32 sends it.
 *
 *  To overcome this, the task sends the current control signal ("+++RDY" at first) every
 *  GetControlSignalDelay() ticks, 2 seconds, until the SPI interface is ready, so an STM32
 *  that missed one sees the next.  The task waits that long on the binary synchronisation
 *  semaphore.  The semaphore is a wake up and not a lock: SpiPostSetupCallback gives it
 *  when the SPI interface has been set up for a transaction.  The first time, the callback
 *  also changes the signal to "+++SIR" and the delay to portMAX_DELAY, so from then on the
 *  signal is sent only when the semaphore is given.
 *
 *  The signal is sent whether the take succeeded or timed out, so the result is not what
 *  decides it.  A timeout is the periodic resend, and skipping the send on one would stop
 *  the resend that this task exists for (issue #323).  It is only traced.
 *
 *  Note that this method is static in order to allow the C methods in
 *  FreeRTOS to call the method.
 *
 *  @param pvParameters
 *      Pointer to the instance of the request handler.
 */
void SpiTransportProvider::SynchronisationTask(void *pvParameters)
{
    auto *sender = static_cast<SpiTransportProvider *>(pvParameters);
    //
    //  It is important to wait for the outbound message queue to be
    //  created before we try to process any messages.
    //
    while (true)
    {
        //
        //  Only the trace message reads this, and trace messages compile out of a release build.
        //
        [[maybe_unused]] const bool signalled = (xSemaphoreTake(sender->_synchronisationSemaphore, sender->GetControlSignalDelay()) == pdTRUE);
        TRACE_MESSAGE("SynchronisationTask: %s", signalled ? "given by the post setup callback" : "timed out, sending the signal again");
        SpiTransportProvider::SendControlMessageToStm32(sender->GetControlSignalMessage());
    }
}

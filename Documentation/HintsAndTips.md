# Hints and Tips

## Main Program Loop

`app_main` (`main/AppMain.cpp`) sets up logging, NVS and the other services and then does little more than instantiate the `SpiTransportProvider` and `MessageDispatcher` classes before it returns, which ends the main task.

```C++
auto *spi = new SpiTransportProvider();
_messageDispatcher = new MessageDispatcher(spi);
```

A message can be sent through to the ESP32 message processing system without needing to involve the STM32 by queueing it on the dispatcher.  The request must be on the heap: the handler sends the request back as its response, and the transport deletes it once the response has been sent to the STM32.

```C++
Message *message = Message::CreateOnHeap(MessageTypes::Header, Esp32Interfaces::WiFi, WiFiFunction::GetAccessPoints, StatusCodes::CompletedOk);

_messageDispatcher->QueueMessageForEsp32(message);
```

The above is useful for debugging as it reduces the number of elements in the system being debugged.

It is often necessary to add a message payload to the message in order to pass data through to the function being requested.

## Messages and Responses

Message payloads in the `Messages.json` file are normally defined in pairs having the postfix `Request` and `Response`.

The exception are messages that can be dealt with by one of two common responses:

* `IntegerResponse`
* `IntegerAndErrnoResponse`

The `IntegerResponse` message payload is used to respond to messages such as the POSIX `socket` API.  This API returns a simple integer as its response.

The `IntegerAndErrnoResponse` message payload is used to respond to messages such as the POSIX `connect` API.  This method responds with an integer result to the method call.  It also sets `errno` to indicate any error condition that may have occurred.

## General Message Processing

Where possible the processing of the requests has followed the same formula for each request performing the following actions in sequence:

* Extraction of the request payload
* Free any payload resources to keep heap usage as low as possible
* Process the request
* Create response payload
* Use the original request header and add the response payload
* Free any heap resources that are no longer needed used in processing the request
* Queue the response


## `DispatchRequest` Method

`DispatchRequest` is the main entry point for requests from the STM32.  This is required as it is a pure virtual function on the `RequestHandlerBase` base class.

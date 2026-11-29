/**
 * @file ProgressiveDelay.hpp
 * @author Mark Stevens
 * @brief Class definition for the Progressive Delay class.
 * @date 2024-06-20
 *
 * @copyright Copyright (c) 2024 Wilderness Labs
 */

#pragma once

#include "sdkconfig.h"

#include <cstdint>

/**
 * @brief Provide a mechanism for implementing a progressive delay for retry events.
 */
class ProgressiveDelay
{
public:
    /**
     *  @brief Name of the component / task for the WiFi system.
     */
    static const char *COMPONENT_NAME;

    /**
     * @brief Construct a new Progressive Delay object
     */
    ProgressiveDelay();

    /**
     * @brief Destroy the Progressive Delay object
     */
    ~ProgressiveDelay() = default;

    /**
     * @brief Restart the Progressive Delay
     */
    void Restart();

    /**
     * @brief Delay for the current period and move the index onto the next period.
     */
    void Delay();

    /**
     * @brief Get the Current Delay Period object
     *
     * @return uint32_t Delay in milliseconds.
     */
    [[nodiscard]] uint32_t GetCurrentDelayPeriod() const
    {
        return _delayPeriods[_currentPeriod];
    }

private:
    /**
     * @brief Index of the next period to be used.
     */
    uint32_t _currentPeriod = 0;

    /**
     * @brief Delays in milliseconds.
     */
    static uint32_t _delayPeriods[];
};
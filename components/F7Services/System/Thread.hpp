/**
 * @file Thread.hpp
 * @author Mark Stevens
 * @brief Thread class used by the ThreadPool to execute methods.
 * @date 2021-01-14
 *
 * @copyright Copyright (c) 2021 Wilderness Labs
 */

#pragma once

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/**
 *  @brief Type definition for the method that will be called by the Task method.
 */
using method_t = void (*)(void *);

/**
 *  @brief ThreadPool method that will be called to indicate that this Thread has completed the execution of the method.
 */
using task_completed_method_t = void (*)();

/**
 *  @brief Thread class used by ThreadPool to execute tasks/methods.
 */
class Thread
{
private:
    /**
     *  @brief Stack size for the threads.
     *
     *  The socket calls used at most 1312 bytes when measured on a board (issue #616).  With 8 KB
     *  stacks, a pool of 8 threads leaves too little memory for Bluetooth to start.
     */
    static constexpr uint32_t TASK_STACK_SIZE = 4096;

    /**
     *  @brief Name used to identify this thread.
     */
    char *_name = nullptr;

    /**
     *  @brief Task handle for the FreeRTOS thread associated with this thread.
     */
    TaskHandle_t _taskHandle = nullptr;

    /**
     *  @brief Lock for controlling access to the members of this class.
     */
    SemaphoreHandle_t _mutex = nullptr;

    /**
     *  @brief Semaphore that will be used to trigger the execution of the _method.
     */
    SemaphoreHandle_t _executeMethod = nullptr;

    /**
     *  @brief Method to be execute by the task.
     */
    method_t _method = nullptr;

    /**
     *  @brief First parameter to the passed to the method.
     */
    void *_parameter = nullptr;

    /**
     *  @brief Task handle for the task that will actually execute the method.
     */
    task_completed_method_t _taskCompletedMethod = nullptr;

    /**
     *  @brief Indicate if this thread is actually running a method.
     */
    bool _isBusy = false;

    /**
     *  @brief Constructor for the thread.
     */
    Thread();

    /**
     *  @brief Task that is spawned off into the FreeRTOS task that will execute methods.
     */
    static void Task(void *taskParameters);

public:
    /**
     *  @brief Name of the component / task for the Thread class.
     */
    static const char *COMPONENT_NAME;

    /**
     *  @brief Constructor that should be used by the application.
     */
    explicit Thread(char *name, task_completed_method_t taskCompletedMethod);

    /**
     *  @brief Destructor for the thread.
     */
    ~Thread();

    /**
     * @brief Deleted copy constructor, a copy would share and then double free the owned storage.
     */
    Thread(const Thread &other) = delete;

    /**
     * @brief Deleted copy assignment operator, a copy would share and then double free the owned storage.
     */
    Thread &operator=(const Thread &other) = delete;

    /**
     * @brief Deleted move constructor to prevent moving.
     */
    Thread(Thread &&other) = delete;

    /**
     * @brief Deleted move assignment operator to prevent move assignment.
     */
    Thread &operator=(Thread &&other) = delete;

    /**
     *  @brief Execute a method on this threads task passing the required parameters
     */
    void Execute(method_t method, void *parameter);

    /**
     *  @brief Claim this thread and execute a method on it if it is idle, as one atomic step.
     */
    bool TryExecute(method_t method, void *parameter);

    /**
     *  @brief Indicate if this thread is busy.
     */
    bool IsBusy();

    /**
     *  @brief Take the execution semaphore putting the thread into a holding state.
     */
    void TakeExecutionSemaphore();

    /**
     *  @brief Set the class as completed and ready to execute another method.
     */
    void TaskCompleted();

    /**
     *  @brief Get the task name (used for debugging and identification purposes).
     */
    char *GetTaskName();

    /**
     *  @brief Get the method that should be executed in the FreeRTOS task.
     */
    method_t GetMethod();

    /**
     *  @brief Get the parameters that should be passed to the method.
     */
    void *GetParameter();
};

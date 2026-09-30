#pragma once

enum class QueueState
{
    Open, // 队列处于开放状态，生产者可以继续向队列中添加帧，消费者可以继续从队列中取出帧。
    Finished,  // 队列处于结束状态，生产者已经完成了帧的生产，消费者可以继续从队列中取出剩余的帧，但不能再添加新的帧。
    Cancelled  // 队列处于取消状态，生产者和消费者都应该停止操作，队列中的帧将被丢弃。
};

enum class QueuePushResult
{
    Pushed,  // 成功将帧添加到队列中。
    Finished,  // 队列已经处于结束状态，不能再添加新的帧。
    Cancelled // 队列已经处于取消状态，不能再添加新的帧。
};

enum class QueuePopResult
{
    Item,  // 成功从队列中取出一个帧。
    Drained,  // 队列已经处于结束状态，并且队列中没有剩余的帧可以取出。
    Cancelled  // 队列已经处于取消状态，不能再取出帧。
};
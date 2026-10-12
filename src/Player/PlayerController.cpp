
#include "Player/PlayerController.h"
#include "Pipeline/MediaPipeline.h"

#include <cmath>
#include <utility>
#include <system_error>


PlayerController::PlayerController()
    : PlayerController([]()
      {
          return std::make_unique<MediaPipeline>();
      })
{
}

PlayerController::PlayerController(PipelineFactory factory)
    : pipeline_factory_(std::move(factory))
{
}


PlayerController::~PlayerController()
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    stop_locked();
}


bool PlayerController::open(const std::string& filename)
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    if(filename.empty())
    {
        last_error_ = "Media path is empty";
        return false;
    }

    // 回收旧会话。这里不能仅凭 stop() 的返回值
    // 判断旧会话是否可以释放。
    if(pipeline_)
    {
        stop_locked();
        pipeline_.reset();
    }

    
    if(!pipeline_factory_)
    {
        last_error_ = "Pipeline factory is not configured";
        return false;
    }

    auto next = pipeline_factory_();

    if(!next)
    {
        last_error_ = "Pipeline factory returned null";
        return false;
    }

    // 新建播放会话时恢复 Controller 保存的音量状态。
    if(!next->set_volume(volume_))
    {
        last_error_ = "Failed to apply saved volume";
        return false;
    }

    next->set_muted(muted_);


    if(!next->open(filename))
    {
        last_error_ = "Failed to open media: " + filename;
        return false;
    }

    if(!next->prepare_decoder())
    {
        last_error_ = "Failed to prepare media decoder: " + filename;
        return false;
    }

    if(!next->start())
    {
        last_error_ = "Failed to start playback: " + filename;
        return false;
    }

    pipeline_ = std::move(next);

    MediaPipeline* session = pipeline_.get();

    try
    {
        wait_thread_ = std::thread([session]()
        {
            session->wait();
        });
    }
    catch(const std::system_error&)
    {
        // 如果线程创建失败，必须先停止 Pipeline。
        pipeline_->stop();
        pipeline_.reset();

        last_error_ = "Failed to create playback wait thread";
        return false;
    }

    // 新会话成功建立后才清除旧错误。
    last_error_.clear();

    return true;
}


bool PlayerController::pause()
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    return pipeline_ && pipeline_->pause();
}

bool PlayerController::resume()
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    return pipeline_ && pipeline_->resume();
}

bool PlayerController::seek(double seconds)
{
    if(!std::isfinite(seconds) || seconds < 0.0)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(controller_mutex_);

    return pipeline_ && pipeline_->seek(seconds);
}

bool PlayerController::stop()
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    return stop_locked();
}


bool PlayerController::set_volume(double volume)
{
    if(!std::isfinite(volume) || volume < 0.0 || volume > 1.0)
    {
        return false;
    }

    //如果底层设置失败，Controller 不应报告一个实际上没有生效的新音量。
    std::lock_guard<std::mutex> lock(controller_mutex_);

    if(pipeline_ && !pipeline_->set_volume(volume))
    {
        return false;
    }

    volume_ = volume;
    return true;
}

void PlayerController::set_muted(bool muted)
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    if(pipeline_)
    {
        pipeline_->set_muted(muted);
    }

    muted_ = muted;
}

double PlayerController::volume() const
{
    std::lock_guard<std::mutex> lock(controller_mutex_);
    return volume_;
}

bool PlayerController::muted() const
{
    std::lock_guard<std::mutex> lock(controller_mutex_);
    return muted_;
}


bool PlayerController::stop_locked()
{
    if(!pipeline_)
    {
        return true;
    }

    bool result = true;

    const PlayerState state = pipeline_->state();

    if(state == PlayerState::Playing ||
       state == PlayerState::Paused ||
       state == PlayerState::Seeking)
    {
        result = pipeline_->stop();
    }
    else if(state == PlayerState::Stopping)
    {
        // 当前设计中，Stop 由 Controller 串行提交；
        // 此处保守处理，不重复发起 Pipeline::stop()。
        result = false;
    }
    else if(state == PlayerState::Error)
    {
        result = false;
    }

    // 关键：确保 wait() 不再访问 Pipeline。
    if(wait_thread_.joinable())
    {
        wait_thread_.join();
    }

    return result;
}



PlayerSnapshot PlayerController::snapshot() const
{
    std::lock_guard<std::mutex> lock(controller_mutex_);

    PlayerSnapshot result;

    result.volume = volume_;
    result.muted = muted_;

    if(!pipeline_)
    {
        if(!last_error_.empty())
        {
            result.state = PlayerState::Error;
            result.error_message = last_error_;
        }
        return result;
    }


    result.media_info = pipeline_->media_info();

    result.media_info_valid = result.media_info.has_video || result.media_info.has_audio;

    result.state = pipeline_->state();

    result.position_seconds = pipeline_->position_seconds();

    // E1：读取媒体总时长
    const auto duration = pipeline_->duration_seconds();

    if(duration.has_value())
    {
        result.duration_seconds = *duration;
        result.duration_known = true;
    }

    result.error_message = pipeline_->error_message();

    if(!result.error_message.empty())
    {
        result.state = PlayerState::Error;
    }
    else if(!last_error_.empty())
    {
        result.error_message = last_error_;
    }

    return result;
}



#pragma once

#include "Media/Http/HttpRangeClient.h"

#include <memory>

// 创建系统请求执行器。
std::unique_ptr<IHttpRangeBackend> make_winhttp_range_backend();

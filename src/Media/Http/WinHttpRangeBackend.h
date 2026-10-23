#pragma once

#include "Media/Http/HttpRangeClient.h"

#include <memory>

std::unique_ptr<IHttpRangeBackend> make_winhttp_range_backend();

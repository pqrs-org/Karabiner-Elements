#pragma once

// pqrs::dispatcher v4.2.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "dispatcher/dispatcher.hpp"
#include "dispatcher/dispatcher_client.hpp"
#include "dispatcher/dispatcher_client_constructor_exception_guard.hpp"
#include "dispatcher/time_source.hpp"

#include "dispatcher/extra/debounced_task.hpp"
#include "dispatcher/extra/shared_dispatcher.hpp"
#include "dispatcher/extra/timer.hpp"

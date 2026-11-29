#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <event2/util.h>

namespace Pistache {
// Match the C linkage of Pistache's libevent callback before its friend declaration.
extern "C" void eventCallbackFn(evutil_socket_t, short, void*);
}

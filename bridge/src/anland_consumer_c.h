/*
 * C++ wrapper around the vendored Anland v3 consumer library.
 *
 * The library is plain C (compiled with -std=gnu11) and its public header has
 * no extern "C" guard, so it must be included inside one here to get the C
 * symbol names at link time.
 */
#ifndef ALR_ANLAND_CONSUMER_C_H
#define ALR_ANLAND_CONSUMER_C_H

extern "C" {
#include "libdisplay_consumer/display_consumer.h"
}

#endif  // ALR_ANLAND_CONSUMER_C_H

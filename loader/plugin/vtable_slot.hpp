#pragma once

// Taking over a function pointer the engine keeps in .rdata.

#include <cstdint>

#include "log_sink.hpp"

namespace echo::maploader {

// Whether the slot is readable and still holds the stock function; the log says what it holds instead.
bool slot_holds(void* const* slot, std::uintptr_t stock, const char* what, const LogSink& log);

// Stores `function` and puts the page's protection back. False, with a log line, when the page could not be made writable.
bool store_slot(void** slot, void* function, const char* what, const LogSink& log);

}  // namespace echo::maploader

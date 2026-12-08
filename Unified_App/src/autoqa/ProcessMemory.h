#pragma once

#include <cstdint>

namespace autoqa
{
// This process's resident memory in bytes (working set on Windows), so that a long
// exploration can show whether memory grows with the transitions it makes (a librador
// session once leaked 146 MB). Throws std::runtime_error if the system won't say.
uint64_t residentBytes();
} // namespace autoqa

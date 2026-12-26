#pragma once
#include "Crack.hpp"
#include <cstdint>
#include <string>

namespace fc::skin {

using Log = void (*)(const char *);

bool install(Log log);                                            // GL hooks, once
void setSkin(const std::uint8_t *rgba, int width, int height);    // the real skin (any thread)
void setStyle(const crack::Style &style);                         // any thread
void setActive(bool active);                                      // show the cracked skin
bool applied();                                                   // the skin texture was found

}  // namespace fc::skin

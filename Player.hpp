#pragma once
#include <cstdint>
#include <vector>

namespace fc::player {

struct Addresses {
    std::uintptr_t perspective, getLocalPlayer, updatePlayer, turnDelta, getHead, setHead, shaderParams;
};
struct Callbacks {
    unsigned (*session)();           // 0 = freecam off, otherwise a number that changes at every switch-on
    bool (*showBody)();              // draw the player's own body now
    bool (*tint)(float *rgba);       // plain colour over the body (used when the cracked skin is unavailable)
    void (*log)(const char *);
};

void install(const Addresses &addresses, const Callbacks &callbacks);  // once
void refresh(void *clientInstance);                                    // every frame, game thread
bool readSkin(std::vector<std::uint8_t> &rgba, int &width, int &height);

}  // namespace fc::player

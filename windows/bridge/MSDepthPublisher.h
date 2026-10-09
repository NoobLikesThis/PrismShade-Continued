#pragma once

#include "../transport/MSDepthPacket.h"

#include <vector>

namespace prismshade::windows {

bool publisher_start();
void publisher_stop();
void publish_depth(const DepthHeader &header, std::vector<float> &pixels);

}

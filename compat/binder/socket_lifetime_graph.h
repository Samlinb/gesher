// Reachability of canonical socket capabilities. This part has no native API
// dependencies so ordinary resource graphs can exercise the production rule.
#pragma once

#include "../posix/src/socket_shared_wire.h"

#include <map>
#include <vector>

namespace gesher::socket_lifetime {

struct Node {
  uint32_t internal = 1;  // exact broker-owned section handles, including observer
  uint32_t handles = 0;
  bool known = false;    // false includes a busy canonical gate
  bool reachable = false;
  std::vector<socket_shared::Identity> edges;
};

// Extra handles are application/operation/staging roots. A count smaller
// than the internal snapshot is inconsistent, so also remains conservative.
// There is deliberately no implicit edge between the two ends of a socket.
template <class State>
void Trace(std::map<socket_shared::Identity, State>* nodes) {
  std::vector<socket_shared::Identity> work;
  for (auto& [id, node] : *nodes) {
    node.reachable = !node.known || node.handles != node.internal;
    if (node.reachable) work.push_back(id);
  }
  while (!work.empty()) {
    const auto id = work.back();
    work.pop_back();
    for (const auto& child : nodes->at(id).edges) {
      auto found = nodes->find(child);
      if (found != nodes->end() && !found->second.reachable) {
        found->second.reachable = true;
        work.push_back(child);
      }
    }
  }
}

}  // namespace gesher::socket_lifetime

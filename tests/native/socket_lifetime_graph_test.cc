#include "../../compat/binder/socket_lifetime_graph.h"

#include <cstdio>
#include <initializer_list>

using gesher::socket_shared::Identity;
using gesher::socket_lifetime::Node;
using Graph = std::map<Identity, Node>;

Identity Id(uint64_t value) { return {{value, 0}}; }
Node Known(uint32_t handles, uint32_t internal = 1,
           std::initializer_list<uint64_t> edges = {}) {
  Node node;
  node.handles = handles;
  node.internal = internal;
  node.known = true;
  for (uint64_t child : edges) node.edges.push_back(Id(child));
  return node;
}

int failures = 0, checks = 0;
void Check(const char* name, const Graph& graph, uint64_t id, bool live) {
  ++checks;
  const bool ok = graph.at(Id(id)).reachable == live;
  std::printf("  %s: %s\n", name, ok ? "ok" : "FAIL");
  if (!ok) ++failures;
}

int main() {
  Graph graph{{Id(1), Known(1)}, {Id(2), Known(2)}};
  gesher::socket_lifetime::Trace(&graph);
  Check("observer alone does not retain an endpoint", graph, 1, false);
  Check("an application capability retains its endpoint", graph, 2, true);
  Check("a live peer supplies no implicit ownership edge", graph, 1, false);

  graph = {{Id(1), Known(2, 2, {1})}};
  gesher::socket_lifetime::Trace(&graph);
  Check("an unread self-reference without a root is collected", graph, 1, false);
  graph.at(Id(1)).handles = 3;
  gesher::socket_lifetime::Trace(&graph);
  Check("a real alias preserves a self-reference", graph, 1, true);
  graph.at(Id(1)).handles = 2;
  gesher::socket_lifetime::Trace(&graph);
  Check("closing the alias removes the previous root", graph, 1, false);

  graph = {{Id(1), Known(2, 2, {2})}, {Id(2), Known(2, 2, {1})}};
  gesher::socket_lifetime::Trace(&graph);
  Check("the first endpoint in an unrooted cycle is collected", graph, 1, false);
  Check("the second endpoint in an unrooted cycle is collected", graph, 2, false);
  graph.at(Id(1)).handles = 3;
  gesher::socket_lifetime::Trace(&graph);
  Check("a live alias roots its own queue", graph, 1, true);
  Check("the queue preserves a legitimately in-flight endpoint", graph, 2, true);

  graph = {{Id(1), Known(2, 1, {2})}, {Id(2), Known(2, 2)}};
  gesher::socket_lifetime::Trace(&graph);
  Check("a live listener retains its pending accepted endpoint", graph, 2, true);
  graph.at(Id(1)).handles = 1;
  gesher::socket_lifetime::Trace(&graph);
  Check("the final listener close releases backlog ownership", graph, 1, false);
  Check("an unaccepted endpoint has no independent root", graph, 2, false);
  graph.at(Id(2)).handles = 3;
  gesher::socket_lifetime::Trace(&graph);
  Check("staging a completed accept preserves it after listener close", graph, 2, true);
  Check("staging does not resurrect the listener", graph, 1, false);

  graph = {{Id(1), Known(3, 2)}};
  gesher::socket_lifetime::Trace(&graph);
  Check("an application roots its pending native connect", graph, 1, true);
  graph.at(Id(1)).handles = 2;
  gesher::socket_lifetime::Trace(&graph);
  Check("a pending broker operation alone cannot retain a departed client", graph, 1, false);

  graph = {{Id(1), Known(2, 1, {2})}, {Id(2), Known(2, 2)}};
  gesher::socket_lifetime::Trace(&graph);
  Check("a live receiver permits an outstanding record tail to finish", graph, 2, true);
  graph.at(Id(1)).handles = 1;
  gesher::socket_lifetime::Trace(&graph);
  Check("a tail is not a root when its receiver is unreachable", graph, 2, false);

  graph = {{Id(1), Known(1, 1, {2})}, {Id(2), Known(2, 2)}};
  graph.at(Id(1)).known = false;
  gesher::socket_lifetime::Trace(&graph);
  Check("a busy gate or failed native count is conservative", graph, 1, true);
  Check("uncertainty preserves descendants too", graph, 2, true);
  graph.at(Id(1)).known = true;
  graph.at(Id(1)).internal = 2;
  gesher::socket_lifetime::Trace(&graph);
  Check("an inconsistent handle snapshot cannot authorize retirement", graph, 1, true);

  graph = {{Id(1), Known(1)}, {Id(99), Known(2)}};
  gesher::socket_lifetime::Trace(&graph);
  Check("a departed generation remains unreachable", graph, 1, false);
  Check("a distinct replacement identity keeps its own live capability", graph, 99, true);
  std::printf("socket lifetime graph: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}

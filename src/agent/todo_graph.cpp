// todo_graph.cpp - dependency graph solver (see the header).
#include "todo_graph.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace fs {

TodoGraph solve_todo_graph(const std::vector<TodoItem>& items) {
  TodoGraph g;
  g.nodes.push_back(TodoGraphNode());  // START = id 0
  std::map<int, size_t> index;         // id -> index in g.nodes
  for (size_t i = 0; i < items.size(); ++i) {
    TodoGraphNode n;
    n.id = items[i].id;
    index[items[i].id] = g.nodes.size();
    g.nodes.push_back(n);
  }

  // Edges: dependency -> item. Dependency-free items hang off START.
  for (size_t i = 0; i < items.size(); ++i) {
    const TodoItem& it = items[i];
    std::map<int, size_t>::const_iterator self = index.find(it.id);
    if (self == index.end()) continue;
    if (it.deps.empty()) {
      g.nodes[0].children.push_back(it.id);
      continue;
    }
    for (size_t k = 0; k < it.deps.size(); ++k) {
      std::map<int, size_t>::const_iterator dep = index.find(it.deps[k]);
      if (dep == index.end()) {
        if (std::find(g.unknown_deps.begin(), g.unknown_deps.end(), it.deps[k]) ==
            g.unknown_deps.end()) {
          g.unknown_deps.push_back(it.deps[k]);
        }
        // An unknown dependency can never be satisfied; keep the item out of
        // the ready set but still link it to START so the graph stays connected
        // for the caller that wants to draw it.
        if (std::find(g.nodes[0].children.begin(), g.nodes[0].children.end(),
                      it.id) == g.nodes[0].children.end()) {
          g.nodes[0].children.push_back(it.id);
        }
        continue;
      }
      g.nodes[dep->second].children.push_back(it.id);
    }
  }
  g.ready = g.nodes[0].children;

  // Kahn's algorithm over the REAL edges. START (node 0) is virtual and always
  // "done", so an edge FROM it is not a prerequisite: counting it left every
  // dependency-free item with in-degree 1, the queue started EMPTY, and the
  // whole graph was reported as a cycle.
  std::map<int, int> indeg;
  for (size_t i = 1; i < g.nodes.size(); ++i) indeg[g.nodes[i].id] = 0;
  for (size_t i = 1; i < g.nodes.size(); ++i) {
    for (size_t k = 0; k < g.nodes[i].children.size(); ++k) {
      int child = g.nodes[i].children[k];
      if (indeg.count(child)) ++indeg[child];
    }
  }
  std::vector<int> queue;
  for (std::map<int, int>::const_iterator it = indeg.begin(); it != indeg.end();
       ++it) {
    if (it->second == 0) queue.push_back(it->first);
  }
  std::sort(queue.begin(), queue.end());
  size_t qi = 0;
  while (qi < queue.size()) {
    int cur = queue[qi++];
    g.order.push_back(cur);
    std::map<int, size_t>::const_iterator ci = index.find(cur);
    if (ci == index.end()) continue;
    const std::vector<int>& kids = g.nodes[ci->second].children;
    for (size_t k = 0; k < kids.size(); ++k) {
      int child = kids[k];
      std::map<int, int>::iterator di = indeg.find(child);
      if (di == indeg.end()) continue;
      if (--di->second == 0) {
        queue.push_back(child);
        std::sort(queue.begin() + static_cast<long>(qi), queue.end());
      }
    }
  }
  if (g.order.size() != items.size()) {
    std::set<int> placed(g.order.begin(), g.order.end());
    for (size_t i = 0; i < items.size(); ++i) {
      if (!placed.count(items[i].id)) g.cycle.push_back(items[i].id);
    }
  }
  return g;
}

}  // namespace fs

// todo_graph.hpp - dependency graph solver for the task list.
//
// A todo item may name the items it waits for (`deps`). Parallel subagents need
// to know which items can start NOW and which must wait: the list order is not
// the dependency order.
//
// The solver builds a DAG with ONE virtual start node (id 0):
//
//   * an item with NO dependencies gets an edge  START -> item
//   * an item WITH dependencies gets an edge from EVERY dependency -> item
//
// so "what can run right now" is "every child of START whose parents are all
// done", and the topological order is a valid launch order for parallel
// workers. A cycle is reported instead of hanging: the involved items are
// returned in `cycle` and excluded from `order`.
#pragma once

#include <string>
#include <vector>

#include "todo_store.hpp"

namespace fs {

struct TodoGraphNode {
  int id = 0;                 // 0 = the virtual START node
  std::vector<int> children;  // edges out of this node (what may start after it)
};

struct TodoGraph {
  // All nodes, START first. Edges point from a prerequisite to the item that
  // waits for it.
  std::vector<TodoGraphNode> nodes;
  // Launch order (topological). Items in a cycle are NOT listed.
  std::vector<int> order;
  // Items that can start immediately (children of START).
  std::vector<int> ready;
  // Ids in a dependency cycle (empty when the graph is valid).
  std::vector<int> cycle;
  // A dependency id that does not exist in the list (empty when valid).
  std::vector<int> unknown_deps;
  bool ok() const { return cycle.empty() && unknown_deps.empty(); }
};

TodoGraph solve_todo_graph(const std::vector<TodoItem>& items);

}  // namespace fs

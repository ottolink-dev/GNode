/* Copyright (c) 2023 Otto Link. Distributed under the terms of the GNU General
 * Public License. The full license is in the file LICENSE, distributed with
 * this software. */
#include <algorithm>
#include <atomic>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <queue>
#include <typeindex>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wrange-loop-construct"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wreturn-type"

#include "demekgraph/updated/include/graph.hpp"
#include "demekgraph/updated/include/layout.hpp"

#pragma GCC diagnostic pop

#include "gnode/graph.hpp"
#include "gnode/logger.hpp"
#include "gnode/thread_pool.hpp"

namespace gnode
{

namespace
{
thread_local const std::function<bool()> *g_active_is_cancelled = nullptr;

class ScopedCancelPredicate
{
public:
  explicit ScopedCancelPredicate(const std::function<bool()> *p_predicate)
      : previous(g_active_is_cancelled)
  {
    if (p_predicate && *p_predicate) g_active_is_cancelled = p_predicate;
  }

  ~ScopedCancelPredicate() { g_active_is_cancelled = this->previous; }

  ScopedCancelPredicate(const ScopedCancelPredicate &) = delete;
  ScopedCancelPredicate &operator=(const ScopedCancelPredicate &) = delete;

private:
  const std::function<bool()> *previous;
};

bool is_execution_cancelled(
    const std::function<bool()> *p_local_predicate = nullptr)
{
  if (p_local_predicate && *p_local_predicate && (*p_local_predicate)())
    return true;

  return g_active_is_cancelled && *g_active_is_cancelled &&
         (*g_active_is_cancelled)();
}

void collect_downstream_iterative(
    const std::vector<std::string>                        &roots,
    std::vector<std::string>                              &out_visited,
    const std::map<std::string, std::vector<std::string>> &connectivity_dw)
{
  std::unordered_set<std::string> seen;
  std::vector<std::string>        stack = roots;

  while (!stack.empty())
  {
    std::string node_id = std::move(stack.back());
    stack.pop_back();

    if (!seen.insert(node_id).second) continue;

    out_visited.push_back(node_id);

    auto it = connectivity_dw.find(node_id);
    if (it == connectivity_dw.end()) continue;

    for (const auto &dw_id : it->second)
    {
      if (!seen.contains(dw_id)) stack.push_back(dw_id);
    }
  }
}

std::string escape_label(const std::string &label)
{
  std::string escaped;
  escaped.reserve(label.size());

  for (const char ch : label)
  {
    if (ch == '"' || ch == '\\') escaped.push_back('\\');
    escaped.push_back(ch);
  }

  return escaped;
}

std::string escape_mermaid_label(const std::string &label)
{
  std::string escaped;
  escaped.reserve(label.size());

  for (const char ch : label)
  {
    if (ch == '"')
      escaped += "&quot;";
    else if (ch == '[' || ch == ']' || ch == '(' || ch == ')')
      escaped.push_back(' ');
    else
      escaped.push_back(ch);
  }

  return escaped;
}
} // namespace

std::string Graph::add_node(const std::shared_ptr<Node> &p_node,
                            const std::string           &id)
{
  if (!p_node)
    throw std::invalid_argument("Graph::add_node: node pointer cannot be null");

  std::string node_id = id;

  // Generate the next unused numeric ID if none is provided
  if (node_id.empty())
  {
    do
    {
      node_id = std::to_string(this->id_count++);
    } while (!this->is_node_id_available(node_id));
  }
  else if (!this->is_node_id_available(node_id))
  {
    throw std::runtime_error("Node ID already used: " + node_id);
  }

  // Add the node to the map and store the ID within the node (in case of)
  this->nodes[node_id] = p_node;
  p_node->set_id(node_id);

  // keep track of the parent graph
  p_node->set_p_graph(this);

  return node_id;
}

void Graph::clear()
{
  for (auto &[_, p_node] : this->nodes)
    if (p_node) p_node->set_p_graph(nullptr);

  this->nodes.clear();
  this->links.clear();
  this->id_count = 0;
}

std::vector<Point> Graph::compute_graph_layout_sugiyama()
{
  std::vector<Point> points;
  const size_t       num_nodes = this->nodes.size();

  // Create an adjacency list for the Sugiyama procedure
  std::vector<std::vector<size_t>> adj(num_nodes);

  // Build a node ID to node index map
  std::map<std::string, size_t> node_idx;
  size_t                        idx = 0;

  for (const auto &[nid, p_node] : this->nodes)
    node_idx[nid] = idx++;

  // Populate the adjacency list using downstream connectivity
  const auto connectivity = this->get_connectivity_downstream();

  for (const auto &[nid, to_ids] : connectivity)
  {
    size_t from_idx = node_idx.at(nid);
    for (const auto &to_id : to_ids)
      adj[from_idx].push_back(node_idx.at(to_id));
  }

  // Build the graph using the adjacency list
  graph_builder gb;

  for (size_t i = 0; i < adj.size(); ++i)
    for (size_t j : adj[i])
      gb.add_edge(i, j);

  graph graph = gb.build();

  // Set Sugiyama layout attributes
  attributes attr;
  attr.node_size = 0;
  attr.node_dist = 1;
  attr.layer_dist = 1;

  // Compute Sugiyama layout
  sugiyama_layout layout(graph, attr);

  // Convert layout vertices to points (reverse x and y for horizontal layout)
  points.reserve(layout.vertices().size());

  for (const auto &vertex : layout.vertices())
    points.emplace_back(vertex.pos.y, vertex.pos.x);

  // Make coordinates start at zero
  float min_x = std::numeric_limits<float>::max();
  float min_y = std::numeric_limits<float>::max();

  for (const auto &p : points)
  {
    min_x = std::min(min_x, p.x);
    min_y = std::min(min_y, p.y);
  }

  for (auto &p : points)
  {
    p.x -= min_x;
    p.y -= min_y;
  }

  return points;
}

void Graph::export_to_graphviz(const std::string &fname,
                               const std::string &graph_label)
{
  std::ofstream file(fname);

  if (!file.is_open())
    throw std::runtime_error("Failed to open file: " + fname);

  file << "digraph root {\n";
  file << "label=\"" << graph_label << "\";\n";
  file << "labelloc=\"t\";\n";
  file << "rankdir=TD;\n";
  file << "ranksep=0.5;\n";
  file << "node [shape=record];\n";

  // Output nodes with their labels
  for (const auto &[id, p_node] : this->nodes)
    file << "\"" << escape_label(id) << "\" [label=\""
         << escape_label(p_node->get_label()) << "\"];\n";

  // Output edges
  const auto connectivity = this->get_connectivity_downstream();

  for (const auto &[from_id, to_ids] : connectivity)
    for (const auto &to_id : to_ids)
      file << "\"" << escape_label(from_id) << "\" -> \""
           << escape_label(to_id) << "\";\n";

  file << "}\n";
}

void Graph::export_to_mermaid(const std::string &fname,
                              const std::string &graph_label)
{
  std::ofstream f(fname);

  if (!f.is_open())
    throw std::runtime_error("Failed to open file: " + fname);

  f << "---" << std::endl;
  f << "title: " << graph_label << std::endl;
  f << "---" << std::endl;
  f << "flowchart LR" << std::endl;

  // nodes
  for (const auto &[id, p_node] : this->nodes)
    f << "    " << id << "([\"" << escape_mermaid_label(p_node->get_label())
      << "\"])\n";

  // Output edges
  const auto connectivity = this->get_connectivity_downstream();

  for (const auto &[from_id, to_ids] : connectivity)
    for (const auto &to_id : to_ids)
      f << from_id << " --> " << to_id << ";\n";
}

std::map<std::string, std::vector<std::string>> Graph::
    get_connectivity_downstream() const
{
  std::map<std::string, std::vector<std::string>> connectivity;

  // to get all the nodes in the mapping, even if they have no node
  // downstream
  for (const auto &[nid, _] : this->nodes)
    connectivity[nid] = {};

  for (const auto &link : this->links)
    connectivity[link.from].push_back(link.to);

  return connectivity;
}

std::vector<std::string> Graph::get_connectivity_downstream(
    const std::string &node_id) const
{
  std::vector<std::string> connectivity = {};

  for (const auto &link : this->links)
  {
    if (link.from == node_id) connectivity.push_back(link.to);
  }

  return connectivity;
}

std::map<std::string, std::vector<std::string>> Graph::
    get_connectivity_upstream() const
{
  std::map<std::string, std::vector<std::string>> connectivity;

  // to get all the nodes in the mapping, even if they have no node
  // upstream
  for (const auto &[nid, _] : this->nodes)
    connectivity[nid] = {};

  for (const auto &link : this->links)
    connectivity[link.to].push_back(link.from);

  return connectivity;
}

std::vector<std::string> Graph::get_connectivity_upstream(
    const std::string &node_id) const
{
  std::vector<std::string> connectivity = {};

  for (const auto &link : this->links)
  {
    if (link.to == node_id) connectivity.push_back(link.from);
  }

  return connectivity;
}

std::vector<LinkView> Graph::get_link_views(const std::string &node_id) const
{
  std::vector<gnode::LinkView> link_views = {};

  for (const auto &link : this->get_links())
  {
    if (link.from == node_id || link.to == node_id)
    {
      Node *p_from = this->get_node(link.from);
      Node *p_to = this->get_node(link.to);

      if (!p_from || !p_to) continue;

      LinkView data(link, *p_from, *p_to);
      link_views.push_back(data);
    }
  }

  return link_views;
}

std::vector<std::string> Graph::plan_update_nodes(
    const std::vector<std::string> &node_ids,
    bool                            all,
    bool                            throw_on_cycle) const
{
  if (all)
  {
    std::vector<std::string> sorted = this->topological_sort(node_ids);

    if (throw_on_cycle && sorted.size() != node_ids.size())
      throw std::runtime_error(
          "Graph::plan_update_nodes: cycle detected in nodes to update.");

    return sorted;
  }

  for (const auto &node_id : node_ids)
  {
    if (!this->nodes.contains(node_id))
      throw std::runtime_error("Graph::get_nodes_to_update: unknown node id: " +
                               node_id);
  }

  std::unordered_set<std::string> requested_ids(node_ids.begin(),
                                                node_ids.end());

  const auto connectivity_up = this->get_connectivity_upstream();

  for (const auto &node_id : node_ids)
  {
    for (const auto &id_up : connectivity_up.at(node_id))
    {
      // Skip upstreams that are part of this same update batch.
      if (requested_ids.contains(id_up)) continue;

      Node *p_node = this->get_node(id_up);

      if (p_node && p_node->is_dirty)
      {
        Logger::log()->trace("Graph::update: no update of the graph");
        return {};
      }
    }
  }

  std::vector<std::string> dirty_node_ids;
  const auto               connectivity_dw = this->get_connectivity_downstream();

  collect_downstream_iterative(node_ids, dirty_node_ids, connectivity_dw);

  std::vector<std::string> sorted = this->topological_sort(dirty_node_ids);

  if (throw_on_cycle && sorted.size() != dirty_node_ids.size())
    throw std::runtime_error(
        "Graph::plan_update_nodes: cycle detected in nodes to update.");

  return sorted;
}

std::vector<std::string> Graph::get_nodes_to_update(
    const std::vector<std::string> &node_ids) const
{
  return this->plan_update_nodes(node_ids,
                                 /*all=*/false,
                                 /*throw_on_cycle=*/false);
}

std::vector<std::string> Graph::get_nodes_to_update(
    const std::string &node_id) const
{
  return this->get_nodes_to_update(std::vector<std::string>{node_id});
}

bool Graph::has_cycle() const
{
  std::vector<std::string> all_nodes;

  for (const auto &[id, _] : nodes)
    all_nodes.push_back(id);

  auto sorted = topological_sort(all_nodes);

  return sorted.size() != all_nodes.size();
}

bool Graph::is_node_id_available(const std::string &node_id) const
{
  return !this->nodes.contains(node_id);
}

bool Graph::is_reachable(const std::string              &start,
                         const std::string              &target,
                         std::unordered_set<std::string> visited) const
{
  if (start == target) return true;
  if (visited.contains(start)) return false;

  std::unordered_map<std::string, std::vector<std::string>> adjacency;
  adjacency.reserve(this->nodes.size());

  for (const auto &link : this->links)
    adjacency[link.from].push_back(link.to);

  std::vector<std::string> stack;
  stack.push_back(start);
  visited.insert(start);

  while (!stack.empty())
  {
    std::string current = std::move(stack.back());
    stack.pop_back();

    auto it = adjacency.find(current);
    if (it == adjacency.end()) continue;

    for (const auto &next : it->second)
    {
      if (next == target) return true;
      if (visited.insert(next).second) stack.push_back(next);
    }
  }

  return false;
}

bool Graph::new_link(const std::string &from,
                     int                port_from,
                     const std::string &to,
                     int                port_to)
{
  Link new_link(from, port_from, to, port_to);

  // Locate any exact duplicate or existing binding on (to, port_to) in one pass
  auto existing_input_it = this->links.end();
  for (auto it = this->links.begin(); it != this->links.end(); ++it)
  {
    if (*it == new_link) return false;
    if (it->to == to && it->port_to == port_to) existing_input_it = it;
  }

  auto from_node_it = this->nodes.find(from);
  if (from_node_it == this->nodes.end())
    throw std::runtime_error("Source node not found: " + from);

  auto to_node_it = this->nodes.find(to);
  if (to_node_it == this->nodes.end())
    throw std::runtime_error("Destination node not found: " + to);

  auto *p_from_node = from_node_it->second.get();
  auto *p_to_node = to_node_it->second.get();

  std::shared_ptr<BaseData> from_data = p_from_node->get_output_data(port_from);

  // Validate destination port index and direction before type check
  if (port_to < 0 || port_to >= p_to_node->get_nports())
    throw std::out_of_range("Invalid input port index");

  if (p_to_node->get_ports()[port_to]->get_port_type() != PortType::IN)
    throw std::invalid_argument("Invalid port type, should be an input");

  // Reject incompatible port types instead of storing a null weak_ptr and a
  // dangling Link entry.
  if (std::type_index(p_from_node->get_ports()[port_from]->get_type_info()) !=
      std::type_index(p_to_node->get_ports()[port_to]->get_type_info()))
    return false;

  // Bind the input data on the destination node
  p_to_node->set_input_data(from_data, port_to);

  // Replace any previous link targeting the same destination input port so
  // topology stays consistent with the active data binding.
  if (existing_input_it != this->links.end())
    *existing_input_it = std::move(new_link);
  else
    this->links.push_back(std::move(new_link));

  return true;
}

bool Graph::new_link(const std::string &from,
                     const std::string &port_label_from,
                     const std::string &to,
                     const std::string &port_label_to)
{
  auto from_node_it = this->nodes.find(from);
  if (from_node_it == this->nodes.end())
    throw std::runtime_error("Source node not found: " + from);

  auto to_node_it = this->nodes.find(to);
  if (to_node_it == this->nodes.end())
    throw std::runtime_error("Destination node not found: " + to);

  // Check that the 'from' port is an output port
  if (from_node_it->second->get_port_type(port_label_from) != PortType::OUT)
    throw std::invalid_argument("Port '" + port_label_from + "' on node '" +
                                from + "' must be an output port.");

  // Check that the 'to' port is an input port
  if (to_node_it->second->get_port_type(port_label_to) != PortType::IN)
    throw std::invalid_argument("Port '" + port_label_to + "' on node '" + to +
                                "' must be an input port.");

  // Call the existing connect method using the port indices
  return this->new_link(from,
                        from_node_it->second->get_port_index(port_label_from),
                        to,
                        to_node_it->second->get_port_index(port_label_to));
}

void Graph::print() const
{
  std::cout << "Graph layout\n";

  // --- Nodes

  std::size_t max_id = 2;
  std::size_t max_label = 5;
  for (const auto &[id, p_node] : this->nodes)
  {
    max_id = std::max(max_id, id.size());
    max_label = std::max(max_label, p_node->get_label().size());
  }

  std::cout << "\n  " << std::left << std::setw(max_id) << "id" << "   "
            << std::left << std::setw(max_label) << "label" << "   "
            << "dirty\n";
  std::cout << "  " << std::string(max_id + max_label + 13, '-') << "\n";

  for (const auto &[id, p_node] : this->nodes)
    std::cout << "  " << std::left << std::setw(max_id) << id << "   "
              << std::left << std::setw(max_label) << p_node->get_label()
              << "   " << std::boolalpha << p_node->is_dirty << "\n";
  std::cout << "\n";

  // --- Links

  for (const auto &link : this->links)
  {
    auto *p_from = this->get_node(link.from);
    auto *p_to = this->get_node(link.to);

    if (!p_from || !p_to) continue;

    LinkView view(link, *p_from, *p_to);
    view.print(/* indent */ 2);
  }
  std::cout << "\n";
}

void Graph::on_node_port_removed(const std::string &node_id, int port_index)
{
  for (auto it = this->links.begin(); it != this->links.end();)
  {
    const bool matches_from = (it->from == node_id &&
                               it->port_from == port_index);
    const bool matches_to = (it->to == node_id && it->port_to == port_index);

    if (matches_from || matches_to)
    {
      if (matches_from)
      {
        if (auto *p_to = this->get_node(it->to))
        {
          if (it->port_to >= 0 && it->port_to < p_to->get_nports() &&
              p_to->get_ports()[it->port_to]->get_port_type() == PortType::IN)
          {
            p_to->set_input_data(nullptr, it->port_to);
          }
        }
      }

      it = this->links.erase(it);
      continue;
    }

    if (it->from == node_id && it->port_from > port_index) --it->port_from;
    if (it->to == node_id && it->port_to > port_index) --it->port_to;

    ++it;
  }
}

bool Graph::remove_link(const std::string &from,
                        int                port_from,
                        const std::string &to,
                        int                port_to)
{
  Link link(from, port_from, to, port_to);

  // Check if the link exists
  auto link_it = std::find(this->links.begin(), this->links.end(), link);
  if (link_it == this->links.end()) return false;

  // Ensure the destination node exists before attempting to disconnect
  auto to_node_it = this->nodes.find(to);
  if (to_node_it == this->nodes.end())
    throw std::runtime_error("Destination node not found: " + to);

  // Disconnect nodes by setting the input data to null if port is still valid
  if (port_to >= 0 && port_to < to_node_it->second->get_nports() &&
      to_node_it->second->get_ports()[port_to]->get_port_type() == PortType::IN)
  {
    to_node_it->second->set_input_data(nullptr, port_to);
  }

  // Remove the link from the list of links
  this->links.erase(link_it);

  return true;
}

bool Graph::remove_link(const std::string &from,
                        const std::string &port_label_from,
                        const std::string &to,
                        const std::string &port_label_to)
{
  auto from_node_it = this->nodes.find(from);
  auto to_node_it = this->nodes.find(to);
  if (from_node_it == this->nodes.end() || to_node_it == this->nodes.end())
    return false;

  int port_from = from_node_it->second->get_port_index(port_label_from);
  int port_to = to_node_it->second->get_port_index(port_label_to);
  if (port_from == -1 || port_to == -1) return false;

  return this->remove_link(from, port_from, to, port_to);
}

void Graph::remove_node(const std::string &id)
{
  auto node_it = this->nodes.find(id);
  if (node_it == this->nodes.end())
    throw std::runtime_error("Unknown node ID: " + id);

  // Disconnect node by clearing input data on connected downstream nodes
  for (const auto &link : this->links)
  {
    if (link.from != id) continue;

    auto to_it = this->nodes.find(link.to);
    if (to_it == this->nodes.end()) continue;

    if (link.port_to >= 0 && link.port_to < to_it->second->get_nports() &&
        to_it->second->get_ports()[link.port_to]->get_port_type() ==
            PortType::IN)
    {
      to_it->second->set_input_data(nullptr, link.port_to);
    }
  }

  // Remove links associated with the node
  this->links.erase(
      std::remove_if(this->links.begin(),
                     this->links.end(),
                     [&id](const Link &link)
                     { return link.from == id || link.to == id; }),
      this->links.end());

  // Clear parent back-pointer before removing from the graph
  node_it->second->set_p_graph(nullptr);
  this->nodes.erase(node_it);
}

std::vector<std::string> Graph::topological_sort(
    const std::vector<std::string> &dirty_node_ids) const
{
  // init
  std::unordered_map<std::string, int> in_degree;
  for (const auto &node_id : dirty_node_ids)
    in_degree[node_id] = 0;

  // node links
  const auto connectivity_up = this->get_connectivity_upstream();
  const auto connectivity_dw = this->get_connectivity_downstream();

  // count number of inputs that are also in the dirty set (O(1) lookup)
  for (const auto &node_id : dirty_node_ids)
    for (const auto &up_id : connectivity_up.at(node_id))
      if (in_degree.contains(up_id)) in_degree[node_id]++;

  // collect nodes with no dirty dependencies
  std::queue<std::string> ready;
  for (const auto &[node_id, deg] : in_degree)
    if (deg == 0) ready.push(node_id);

  std::vector<std::string> sorted;

  while (!ready.empty())
  {
    std::string node_id = ready.front();
    ready.pop();
    sorted.push_back(node_id);

    for (const auto &dw_id : connectivity_dw.at(node_id))
    {
      if (!in_degree.contains(dw_id)) continue;

      in_degree[dw_id]--;
      if (in_degree[dw_id] == 0) ready.push(dw_id);
    }
  }

  return sorted;
}

void Graph::update()
{
  Logger::log()->trace("Updating graph...");

  // set all nodes to a "dirty" state
  std::vector<std::string> dirty_node_ids = {};

  for (const auto &[nid, p_node] : this->nodes)
  {
    p_node->is_dirty = true;
    dirty_node_ids.push_back(nid);
  }

  //
  std::vector<std::string> sorted_id = topological_sort(dirty_node_ids);

  Logger::log()->trace("Graph::update: update queue:");
  for (const auto &s : sorted_id)
    Logger::log()->trace("Graph::update: node id: {}", s);

  for (const auto &nid : sorted_id)
  {
    if (is_execution_cancelled()) return;
    if (this->cancel_update_callback && this->cancel_update_callback(nid))
      return;

    Node *p_node = this->get_node(nid);
    if (!p_node) continue;

    this->graph_progress_event.notify(nid, sorted_id, true);

    Logger::log()->trace("Updating node: {}({})", p_node->get_label(), nid);
    p_node->update();

    this->graph_progress_event.notify(nid, sorted_id, false);
  }

  this->post_update();
}

void Graph::update(const std::vector<std::string> &node_ids)
{
  for (const auto &node_id : node_ids)
  {
    if (this->is_node_id_available(node_id))
      throw std::runtime_error("Graph::update: unknown node id: " + node_id);
  }

  std::vector<std::string> sorted_id = this->get_nodes_to_update(node_ids);

  if (sorted_id.empty()) return;

  for (const auto &nid : sorted_id)
  {
    if (is_execution_cancelled()) return;
    if (this->cancel_update_callback && this->cancel_update_callback(nid))
      return;

    Node *p_node = this->get_node(nid);
    if (!p_node) continue;

    this->graph_progress_event.notify(nid, sorted_id, true);

    Logger::log()->trace("Graph::update: updating node: {}({})",
                         p_node->get_label(),
                         nid);
    p_node->is_dirty = true;
    p_node->update();

    this->graph_progress_event.notify(nid, sorted_id, false);
  }

  this->post_update();
}

void Graph::update(const std::string &node_id)
{
  this->update(std::vector<std::string>{node_id});
}

void Graph::remove_orphan_links()
{
  std::erase_if(this->links,
                [this](const Link &link)
                {
                  auto *from_node = this->get_node(link.from);
                  auto *to_node = this->get_node(link.to);
                  if (!from_node || !to_node) return true;

                  if (link.port_from < 0 ||
                      link.port_from >= from_node->get_nports() ||
                      link.port_to < 0 ||
                      link.port_to >= to_node->get_nports())
                    return true;

                  const auto &from_port = from_node->get_ports()[link.port_from];
                  const auto &to_port = to_node->get_ports()[link.port_to];

                  if (from_port->get_port_type() != PortType::OUT ||
                      to_port->get_port_type() != PortType::IN)
                    return true;

                  return std::type_index(from_port->get_type_info()) !=
                         std::type_index(to_port->get_type_info());
                });
}

void Graph::execute_parallel(const std::vector<std::string> &dirty_node_ids,
                             size_t                          num_threads)
{
  ExecuteOptions options;
  options.num_threads = num_threads;
  this->execute_parallel(dirty_node_ids, options);
}

void Graph::execute_parallel(const std::vector<std::string> &dirty_node_ids,
                             const ExecuteOptions           &options)
{
  if (dirty_node_ids.empty()) return;

  // Deduplicate input IDs and map them to dense indices 0..node_count-1.
  std::vector<std::string>                unique_ids;
  std::vector<Node *>                     node_ptrs;
  std::unordered_map<std::string, size_t> index_of;
  unique_ids.reserve(dirty_node_ids.size());
  node_ptrs.reserve(dirty_node_ids.size());
  index_of.reserve(dirty_node_ids.size());

  for (const auto &nid : dirty_node_ids)
  {
    if (index_of.contains(nid)) continue;

    Node *p_node = this->get_node(nid);
    if (!p_node)
      throw std::runtime_error("Graph::execute_parallel: unknown node id: " +
                               nid);

    const size_t idx = unique_ids.size();
    index_of.emplace(nid, idx);
    unique_ids.push_back(nid);
    node_ptrs.push_back(p_node);
    p_node->is_dirty = true;
  }

  const size_t node_count = unique_ids.size();

  // Build dense downstream adjacency and initial in-degrees in one pass over
  // links.
  std::vector<int>                 base_in_degree(node_count, 0);
  std::vector<std::vector<size_t>> dirty_dw(node_count);

  for (const auto &link : this->links)
  {
    auto from_it = index_of.find(link.from);
    if (from_it == index_of.end()) continue;

    auto to_it = index_of.find(link.to);
    if (to_it == index_of.end()) continue;

    dirty_dw[from_it->second].push_back(to_it->second);
    ++base_in_degree[to_it->second];
  }

  // Run Kahn's algorithm on the dense representation to verify acyclicity and
  // build sorted_id for progress events.
  std::vector<int>         kahn_in_degree = base_in_degree;
  std::queue<size_t>       ready;
  std::vector<std::string> sorted_id;
  sorted_id.reserve(node_count);

  for (size_t i = 0; i < node_count; ++i)
  {
    if (kahn_in_degree[i] == 0) ready.push(i);
  }

  while (!ready.empty())
  {
    const size_t idx = ready.front();
    ready.pop();
    sorted_id.push_back(unique_ids[idx]);

    for (const size_t dw_idx : dirty_dw[idx])
    {
      if (--kahn_in_degree[dw_idx] == 0) ready.push(dw_idx);
    }
  }

  if (sorted_id.size() != node_count)
    throw std::runtime_error(
        "Graph::execute_parallel: cycle detected in nodes to update.");

  auto in_degree = std::make_unique<std::atomic<int>[]>(node_count);
  for (size_t i = 0; i < node_count; ++i)
    in_degree[i].store(base_in_degree[i], std::memory_order_relaxed);

  // Pick explicit cancel callback from options or fall back to legacy member.
  const auto cancel_cb = options.cancel_callback ? options.cancel_callback
                                                 : this->cancel_update_callback;

  // Synchronization state outlives both local and borrowed pools because we
  // always wait until active_tasks reaches 0 before returning.
  std::mutex              sync_mutex;
  std::condition_variable sync_cv;

  std::atomic<bool>  cancelled(false);
  std::atomic<int>   remaining_nodes(static_cast<int>(node_count));
  std::atomic<int>   active_tasks(0);
  std::exception_ptr captured_error = nullptr;
  std::mutex         error_mutex;

  auto notify_if_done = [&active_tasks,
                         &remaining_nodes,
                         &cancelled,
                         &sync_mutex,
                         &sync_cv]()
  {
    if (active_tasks.load(std::memory_order_acquire) == 0 &&
        (cancelled.load() || remaining_nodes.load() == 0))
    {
      std::lock_guard<std::mutex> lock(sync_mutex);
      sync_cv.notify_all();
    }
  };

  struct TaskGuard
  {
    std::atomic<int>        &active;
    std::atomic<int>        &remaining;
    std::atomic<bool>       &cancelled;
    std::mutex              &mutex;
    std::condition_variable &cv;

    ~TaskGuard()
    {
      if (this->active.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
          (this->cancelled.load() || this->remaining.load() == 0))
      {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->cv.notify_all();
      }
    }
  };

  // Fast-path single-node or single-thread execution when no persistent pool
  // was requested (preserves worker-thread semantics when p_pool is provided).
  if (!options.p_pool && (node_count == 1 || options.num_threads == 1))
  {
    ScopedCancelPredicate scoped_cancel(&options.is_cancelled);

    for (const auto &nid : sorted_id)
    {
      if (is_execution_cancelled(&options.is_cancelled) ||
          (cancel_cb && cancel_cb(nid)))
        return;

      Node *p_node = node_ptrs[index_of.at(nid)];
      this->graph_progress_event.notify(nid, sorted_id, true);
      p_node->update();
      this->graph_progress_event.notify(nid, sorted_id, false);
    }

    this->post_update();
    return;
  }

  std::unique_ptr<ThreadPool> local_pool;
  ThreadPool                 *p_pool = options.p_pool;

  if (!p_pool)
  {
    local_pool = std::make_unique<ThreadPool>(options.num_threads,
                                              options.thread_setup);
    p_pool = local_pool.get();
  }

  std::function<void(size_t)> schedule_node;

  schedule_node = [this,
                   p_pool,
                   &unique_ids,
                   &node_ptrs,
                   &in_degree,
                   &dirty_dw,
                   &sync_mutex,
                   &sync_cv,
                   &cancelled,
                   &remaining_nodes,
                   &active_tasks,
                   &sorted_id,
                   &captured_error,
                   &error_mutex,
                   &cancel_cb,
                   &options,
                   &schedule_node,
                   &notify_if_done](size_t idx)
  {
    if (cancelled.load()) return;

    active_tasks.fetch_add(1, std::memory_order_acq_rel);

    const bool accepted = p_pool->try_enqueue_detached(
        [this,
         idx,
         &unique_ids,
         &node_ptrs,
         &in_degree,
         &dirty_dw,
         &sync_mutex,
         &sync_cv,
         &cancelled,
         &remaining_nodes,
         &active_tasks,
         &sorted_id,
         &captured_error,
         &error_mutex,
         &cancel_cb,
         &options,
         &schedule_node]()
        {
          TaskGuard guard{active_tasks,
                          remaining_nodes,
                          cancelled,
                          sync_mutex,
                          sync_cv};

          if (cancelled.load()) return;

          try
          {
            const std::string &nid = unique_ids[idx];

            if (is_execution_cancelled(&options.is_cancelled) ||
                (cancel_cb && cancel_cb(nid)))
            {
              cancelled.store(true);
              return;
            }

            ScopedCancelPredicate scoped_cancel(&options.is_cancelled);

            Node *p_node = node_ptrs[idx];

            this->graph_progress_event.notify(nid, sorted_id, true);

            Logger::log()->trace(
                "Graph::update_parallel: updating node: {}({})",
                p_node->get_label(),
                nid);

            p_node->update();

            this->graph_progress_event.notify(nid, sorted_id, false);

            if (cancelled.load()) return;

            for (const size_t dw_idx : dirty_dw[idx])
            {
              const int prev_deg = in_degree[dw_idx].fetch_sub(
                  1,
                  std::memory_order_acq_rel);

              if (prev_deg == 1) schedule_node(dw_idx);
            }

            --remaining_nodes;
          }
          catch (...)
          {
            {
              std::lock_guard<std::mutex> lock(error_mutex);
              if (!captured_error) captured_error = std::current_exception();
            }

            cancelled.store(true);
            --remaining_nodes;
          }
        });

    if (!accepted)
    {
      active_tasks.fetch_sub(1, std::memory_order_acq_rel);
      notify_if_done();
    }
  };

  // Hold a synthetic active count while submitting initial roots so
  // active_tasks cannot transiently drop to zero mid-submission.
  active_tasks.fetch_add(1, std::memory_order_acq_rel);

  for (size_t i = 0; i < node_count; ++i)
  {
    if (base_in_degree[i] == 0) schedule_node(i);
  }

  if (active_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1)
  {
    std::lock_guard<std::mutex> lock(sync_mutex);
    sync_cv.notify_all();
  }

  // Always wait for every active task to finish before touching stack state or
  // returning to callers (required when reusing a persistent ThreadPool).
  {
    std::unique_lock<std::mutex> lock(sync_mutex);
    sync_cv.wait(lock,
                 [&active_tasks, &remaining_nodes, &cancelled]()
                 {
                   return active_tasks.load(std::memory_order_acquire) == 0 &&
                          (remaining_nodes.load() == 0 || cancelled.load());
                 });
  }

  if (local_pool) local_pool->stop_and_join();

  if (captured_error) std::rethrow_exception(captured_error);

  if (!cancelled.load()) this->post_update();
}

std::future<void> Graph::update_async(size_t num_threads)
{
  return std::async(std::launch::async,
                    [this, num_threads]()
                    {
                      Logger::log()->trace(
                          "Updating graph in parallel asynchronously...");

                      std::vector<std::string> dirty_node_ids = {};

                      for (const auto &[nid, _] : this->nodes)
                      {
                        this->get_node_ref_by_id(nid)->is_dirty = true;
                        dirty_node_ids.push_back(nid);
                      }

                      this->execute_parallel(dirty_node_ids, num_threads);
                    });
}

std::future<void> Graph::update_async(const std::vector<std::string> &node_ids,
                                      size_t num_threads)
{
  return std::async(
      std::launch::async,
      [this, node_ids, num_threads]()
      {
        for (const auto &node_id : node_ids)
        {
          if (this->is_node_id_available(node_id))
            throw std::runtime_error("Graph::update_async: unknown node id: " +
                                     node_id);
        }

        std::vector<std::string> dirty_node_ids = this->plan_update_nodes(
            node_ids,
            /*all=*/false,
            /*throw_on_cycle=*/true);

        this->execute_parallel(dirty_node_ids, num_threads);
      });
}

std::future<void> Graph::update_async(const std::string &node_id,
                                      size_t             num_threads)
{
  return this->update_async(std::vector<std::string>{node_id}, num_threads);
}

} // namespace gnode

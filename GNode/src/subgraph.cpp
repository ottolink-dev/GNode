/* Copyright (c) 2023 Otto Link. Distributed under the terms of the GNU General
 * Public License. The full license is in the file LICENSE, distributed with
 * this software. */

#include "gnode/subgraph.hpp"
#include "gnode/logger.hpp"

#include <algorithm>
#include <typeindex>
#include <unordered_set>

namespace gnode
{

void SubGraphNode::auto_bind_ports()
{
  if (!this->subgraph) return;

  // 1. Snapshot incident links in parent graph by port label before mutating
  // ports
  struct LinkSnapshot
  {
    std::string from;
    std::string port_label_from;
    std::string to;
    std::string port_label_to;
  };

  std::vector<LinkSnapshot> incident_links;
  Graph                    *parent_graph = this->get_p_graph();

  if (parent_graph)
  {
    const std::string my_id = this->get_id();
    for (const auto &link : parent_graph->get_links())
    {
      if (link.from == my_id || link.to == my_id)
      {
        Node *p_from = parent_graph->get_node(link.from);
        Node *p_to = parent_graph->get_node(link.to);
        if (p_from && p_to)
        {
          incident_links.push_back({link.from,
                                    p_from->get_port_label(link.port_from),
                                    link.to,
                                    p_to->get_port_label(link.port_to)});
        }
      }
    }

    for (const auto &snap : incident_links)
      parent_graph->remove_link(snap.from,
                                snap.port_label_from,
                                snap.to,
                                snap.port_label_to);
  }

  std::unordered_set<std::string> active_inputs;
  std::unordered_set<std::string> active_outputs;

  auto find_input_binding = [this](const std::string &slot_name)
  {
    return std::ranges::find_if(this->inputs,
                                [&slot_name](const InputBinding &b)
                                { return b.name == slot_name; });
  };

  auto find_output_binding = [this](const std::string &slot_name)
  {
    return std::ranges::find_if(this->outputs,
                                [&slot_name](const OutputBinding &b)
                                { return b.name == slot_name; });
  };

  for (const auto &[_, node_ptr] : this->subgraph->get_nodes())
  {
    auto input_node = std::dynamic_pointer_cast<ISubGraphInputNode>(node_ptr);
    if (input_node && node_ptr->get_nports() > 0)
    {
      const std::string slot_name = input_node->get_slot_name();

      if (active_inputs.contains(slot_name) ||
          active_outputs.contains(slot_name))
        throw std::runtime_error(
            "SubGraphNode::auto_bind_ports: duplicate slot name: " + slot_name);

      active_inputs.insert(slot_name);

      const auto expected_type = std::type_index(
          node_ptr->get_ports()[0]->get_type_info());
      const int existing_idx = this->get_port_index(slot_name);

      if (existing_idx >= 0)
      {
        const auto &existing_port = this->get_ports()[existing_idx];
        const bool  same_signature = existing_port->get_port_type() ==
                                        PortType::IN &&
                                    std::type_index(
                                        existing_port->get_type_info()) ==
                                        expected_type;

        if (!same_signature)
        {
          this->remove_port(existing_idx);
          input_node->register_on_parent(this, slot_name);
        }
      }
      else
      {
        input_node->register_on_parent(this, slot_name);
      }

      if (auto it = find_input_binding(slot_name); it != this->inputs.end())
        it->node = input_node;
      else
        this->inputs.push_back({slot_name, input_node});
    }

    auto output_node = std::dynamic_pointer_cast<ISubGraphOutputNode>(node_ptr);
    if (output_node && node_ptr->get_nports() > 0)
    {
      const std::string slot_name = output_node->get_slot_name();

      if (active_inputs.contains(slot_name) ||
          active_outputs.contains(slot_name))
        throw std::runtime_error(
            "SubGraphNode::auto_bind_ports: duplicate slot name: " + slot_name);

      active_outputs.insert(slot_name);

      const auto expected_type = std::type_index(
          node_ptr->get_ports()[0]->get_type_info());
      const int existing_idx = this->get_port_index(slot_name);

      if (existing_idx >= 0)
      {
        const auto &existing_port = this->get_ports()[existing_idx];
        const bool  same_signature = existing_port->get_port_type() ==
                                        PortType::OUT &&
                                    std::type_index(
                                        existing_port->get_type_info()) ==
                                        expected_type;

        if (!same_signature)
        {
          this->remove_port(existing_idx);
          output_node->register_on_parent(this, slot_name);
        }
      }
      else
      {
        output_node->register_on_parent(this, slot_name);
      }

      if (auto it = find_output_binding(slot_name); it != this->outputs.end())
        it->node = output_node;
      else
        this->outputs.push_back({slot_name, output_node});
    }
  }

  std::erase_if(this->inputs,
                [this, &active_inputs](const InputBinding &binding)
                {
                  if (!active_inputs.contains(binding.name))
                  {
                    this->remove_port(binding.name);
                    return true;
                  }
                  return false;
                });

  std::erase_if(this->outputs,
                [this, &active_outputs](const OutputBinding &binding)
                {
                  if (!active_outputs.contains(binding.name))
                  {
                    this->remove_port(binding.name);
                    return true;
                  }
                  return false;
                });

  // Remove ports left behind by a previous set_subgraph() that are absent from
  // the new child graph.
  for (const auto &port_name : this->stale_bound_ports)
  {
    if (!active_inputs.contains(port_name) &&
        !active_outputs.contains(port_name))
      this->remove_port(port_name);
  }
  this->stale_bound_ports.clear();

  // 3. Reconcile snapshotted links with updated ports
  if (parent_graph)
  {
    for (const auto &snap : incident_links)
    {
      Node *p_from = parent_graph->get_node(snap.from);
      Node *p_to = parent_graph->get_node(snap.to);
      if (!p_from || !p_to) continue;

      const int out_idx = p_from->get_port_index(snap.port_label_from);
      const int in_idx = p_to->get_port_index(snap.port_label_to);

      bool can_rebind =
          (out_idx >= 0 && in_idx >= 0 &&
           p_from->get_ports()[out_idx]->get_port_type() == PortType::OUT &&
           p_to->get_ports()[in_idx]->get_port_type() == PortType::IN &&
           std::type_index(p_from->get_ports()[out_idx]->get_type_info()) ==
               std::type_index(p_to->get_ports()[in_idx]->get_type_info()));

      if (can_rebind)
        parent_graph->new_link(snap.from, out_idx, snap.to, in_idx);
      else
        p_to->is_dirty = true;
    }
  }
}

void SubGraphNode::compute()
{
  // 1. Pull values from parent graph into child NodeIn boundary nodes
  for (auto &[port_name, in_node] : this->inputs)
  {
    in_node->pull_from_parent(this, port_name);
  }

  // 2. Evaluate child graph
  if (this->subgraph)
  {
    this->subgraph->update();
  }

  // 3. Push values from child NodeOut boundary nodes to parent graph
  this->sync_outputs();
}

void SubGraphNode::sync_outputs()
{
  for (auto &[port_name, out_node] : this->outputs)
  {
    if (out_node) out_node->push_to_parent(this, port_name);
  }
}

void SubGraphNode::on_pre_async_compute()
{
  if (!this->subgraph) return;

  for (const auto &[_, node_ptr] : this->subgraph->get_nodes())
  {
    if (node_ptr) node_ptr->on_pre_async_compute();
  }
}

void SubGraphNode::on_async_compute_cancelled()
{
  if (!this->subgraph) return;

  for (const auto &[_, node_ptr] : this->subgraph->get_nodes())
  {
    if (node_ptr) node_ptr->on_async_compute_cancelled();
  }
}

void SubGraphNode::set_subgraph(std::shared_ptr<Graph> new_subgraph)
{
  for (const auto &binding : this->inputs)
    this->stale_bound_ports.push_back(binding.name);

  for (const auto &binding : this->outputs)
    this->stale_bound_ports.push_back(binding.name);

  this->inputs.clear();
  this->outputs.clear();
  this->subgraph = new_subgraph;
}

} // namespace gnode

#include <gtest/gtest.h>

#include "nodes.hpp"

TEST(Ports, Validation)
{
  Value value;

  EXPECT_TRUE(value.has_port("value"));

  EXPECT_TRUE(value.has_port<float>("value"));

  EXPECT_FALSE(value.has_port<int>("value"));

  EXPECT_FALSE(value.has_port("missing"));
}

TEST(GraphLinks, InvalidPorts)
{
  gnode::Graph g;

  auto v = g.add_node<Value>();
  auto a = g.add_node<Add>();

  EXPECT_THROW(g.new_link(v, "does_not_exist", a, "a"), std::runtime_error);
}

TEST(GraphExceptions, GetNodeRefMissing)
{
  gnode::Graph g;
  EXPECT_TRUE(g.get_node_ref_by_id("does_not_exist") == nullptr);
}

TEST(NodeExceptions, GetValueRefExceptions)
{
  Value value;
  EXPECT_THROW(value.get_value_ref<float>("does_not_exist"),
               std::runtime_error);
  EXPECT_THROW(value.get_value_ref<int>("value"), std::runtime_error);
}

TEST(GraphExceptions, UpdateMissingNode)
{
  gnode::Graph g;
  EXPECT_THROW(g.update("does_not_exist"), std::runtime_error);
  EXPECT_THROW(g.update(std::vector<std::string>{"does_not_exist"}),
               std::runtime_error);
}

TEST(GraphUpdate, DirtyBatchWithInternalDependency)
{
  gnode::Graph g;
  auto         v1 = g.add_node<Value>(2.f);
  auto         v2 = g.add_node<Value>(3.f);
  auto         a = g.add_node<Add>();
  auto         b = g.add_node<Negate>();

  g.new_link(v1, "value", a, "a");
  g.new_link(v2, "value", a, "b");
  g.new_link(a, "a + b", b, "a");

  g.get_node(a)->is_dirty = true;
  g.get_node(b)->is_dirty = true;

  g.update({a, b});

  EXPECT_FLOAT_EQ(*g.get_node_ref_by_id<Add>(a)->get_value_ref<float>("a + b"),
                  5.f);
  EXPECT_FLOAT_EQ(*g.get_node_ref_by_id<Negate>(b)->get_value_ref<float>("-a"),
                  -5.f);
}

class IntNode : public gnode::Node
{
public:
  IntNode() : gnode::Node("IntNode")
  {
    this->add_port<int>(gnode::PortType::IN, "in");
  }
  void compute() override {}
};

TEST(GraphLinks, RejectsTypeMismatchAndReplacesExistingInput)
{
  gnode::Graph g;
  auto         v1 = g.add_node<Value>(1.f);
  auto         v2 = g.add_node<Value>(2.f);
  auto         neg = g.add_node<Negate>();
  auto         int_node = g.add_node<IntNode>();

  EXPECT_FALSE(g.new_link(v1, "value", int_node, "in"));
  EXPECT_TRUE(g.get_links().empty());

  ASSERT_TRUE(g.new_link(v1, "value", neg, "a"));
  ASSERT_TRUE(g.new_link(v2, "value", neg, "a"));
  EXPECT_EQ(g.get_links().size(), 1u);

  g.update();
  EXPECT_FLOAT_EQ(*g.get_node_ref_by_id<Negate>(neg)->get_value_ref<float>("-a"),
                  -2.f);
}

TEST(GraphLinks, RemoveNodeAndClearResetParentPointer)
{
  gnode::Graph g;
  auto         n1 = std::make_shared<Value>(1.f);
  auto         n2 = std::make_shared<Value>(2.f);

  auto id1 = g.add_node(n1);
  g.add_node(n2);

  g.remove_node(id1);
  EXPECT_EQ(n1->get_p_graph(), nullptr);
  EXPECT_EQ(n2->get_p_graph(), &g);

  g.clear();
  EXPECT_EQ(n2->get_p_graph(), nullptr);
}

TEST(GraphLinks, AutoIdSkipsOccupiedNumericId)
{
  gnode::Graph g;
  auto         id_explicit = g.add_node(std::make_shared<Value>(1.f), "0");
  auto         id_auto = g.add_node(std::make_shared<Value>(2.f));

  EXPECT_EQ(id_explicit, "0");
  EXPECT_EQ(id_auto, "1");
}

TEST(GraphLinks, RemovePortShiftsIncidentLinks)
{
  gnode::Graph g;
  auto         v = g.add_node<Value>(4.f);
  auto         a = g.add_node<Add>();

  // Link to port index 1 ("b"), then remove port index 0 ("a").
  ASSERT_TRUE(g.new_link(v, 0, a, 1));
  ASSERT_TRUE(g.get_node(a)->remove_port(0));

  ASSERT_EQ(g.get_links().size(), 1u);
  EXPECT_EQ(g.get_links().front().port_to, 0);
  EXPECT_EQ(g.get_node(a)->get_port_label(g.get_links().front().port_to), "b");
}

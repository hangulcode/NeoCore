import system;

struct Node { int cell; float cost; };
list<Node> nodes = [Node(1, 3.0), Node(2, 1.0), Node(3, 2.0)];
nodes.swap(0, 1);
Node first = nodes.remove_swap(0);
Node last = nodes.pop();
Node saved = system.jsonDecode<Node>("{\"cell\":4,\"cost\":0.5}");
print(first.cell);
print(last.cell);
print(nodes[0].cell);
print(saved.cell);

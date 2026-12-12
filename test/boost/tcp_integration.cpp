#include <boost/asio/ip/address.hpp>
#define CATCH_CONFIG_MAIN

#include "catch2/catch.hpp"

#include "Arduino.h"

#include "catch_utils.hpp"

#include "boost/asynctcp.hpp"

WiFiClass WiFi;
ESPClass ESP;

#include "painlessmesh/mesh.hpp"

using PMesh = painlessmesh::Mesh<painlessmesh::Connection>;

using namespace painlessmesh;
painlessmesh::logger::LogClass Log;

class MeshTest : public PMesh {
 public:
  MeshTest(Scheduler *scheduler, size_t id, boost::asio::io_context &io)
      : io_service(io) {
    this->nodeId = id;
    this->init(scheduler, this->nodeId);
    timeOffset = runif(0, 1e09);
    pServer = std::make_shared<AsyncServer>(io_service, this->nodeId);
    painlessmesh::tcp::initServer<painlessmesh::Connection, PMesh>(*pServer,
                                                                   (*this));
  }

  void connect(MeshTest &mesh) {
    auto pClient = new AsyncClient(io_service);
    painlessmesh::tcp::connect<Connection, PMesh>(
        (*pClient), boost::asio::ip::make_address("127.0.0.1"), mesh.nodeId,
        (*this));
  }

  std::shared_ptr<AsyncServer> pServer;
  boost::asio::io_context &io_service;
};

class Nodes {
 public:
  Nodes(Scheduler *scheduler, size_t n, boost::asio::io_context &io)
      : io_service(io) {
    for (size_t i = 0; i < n; ++i) {
      auto m = std::make_shared<MeshTest>(scheduler, i + baseID, io_service);
      if (i > 0) m->connect((*nodes[runif(0, i - 1)]));
      nodes.push_back(m);
    }
  }
  void update() {
    for (auto &&m : nodes) {
      m->update();
      io_service.poll();
    }
  }

  void stop() {
    for (auto &&m : nodes) m->stop();
  }

  auto size() { return nodes.size(); }

  std::shared_ptr<MeshTest> get(size_t nodeId) {
    return nodes[nodeId - baseID];
  }

  size_t baseID = 6481;
  std::vector<std::shared_ptr<MeshTest>> nodes;
  boost::asio::io_context &io_service;
};

SCENARIO("We can setup and connect two meshes over localport") {
  using namespace logger;
  Scheduler scheduler;
  Log.setLogLevel(ERROR);
  boost::asio::io_context io_service;

  PMesh mesh1;
  mesh1.init(&scheduler, 6841);
  std::shared_ptr<AsyncServer> pServer;
  pServer = std::make_shared<AsyncServer>(io_service, 6841);
  painlessmesh::tcp::initServer<Connection, PMesh>(*pServer, mesh1);

  PMesh mesh2;
  mesh2.init(&scheduler, 6842);
  auto pClient = new AsyncClient(io_service);
  painlessmesh::tcp::connect<Connection, PMesh>(
      (*pClient), boost::asio::ip::make_address("127.0.0.1"), 6841, mesh2);

  for (auto i = 0; i < 100; ++i) {
    mesh1.update();
    mesh2.update();
    io_service.poll();
  }

  REQUIRE(layout::size(mesh1.asNodeTree()) == 2);
  REQUIRE(layout::size(mesh2.asNodeTree()) == 2);
}

SCENARIO("The MeshTest class works correctly") {
  using namespace logger;
  Scheduler scheduler;
  Log.setLogLevel(ERROR);
  boost::asio::io_context io_service;

  MeshTest mesh1(&scheduler, 6841, io_service);
  MeshTest mesh2(&scheduler, 6842, io_service);
  mesh2.connect(mesh1);

  for (auto i = 0; i < 100; ++i) {
    mesh1.update();
    mesh2.update();
    io_service.poll();
  }

  REQUIRE(layout::size(mesh1.asNodeTree()) == 2);
  REQUIRE(layout::size(mesh2.asNodeTree()) == 2);
}

SCENARIO("We can send a message using our Nodes class") {
  delay(1000);
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  Nodes n(&scheduler, 12, io_service);

  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(10);
  }

  REQUIRE(layout::size(n.nodes[0]->asNodeTree()) == 12);

  size_t x = 0;
  size_t y = 0;
  std::string z;
  n.nodes[0]->onReceive([&x, &y, &z](auto id, auto msg) {
    ++x;
    y = id;
    z = msg;
  });
  n.nodes[10]->sendSingle(n.nodes[2]->getNodeId(), "Blaat");
  for (auto i = 0; i < 5000; ++i) { n.update(); delay(1); }
  REQUIRE(x == 0);
  REQUIRE(y == 0);
  REQUIRE(z == "");

  n.nodes[10]->sendSingle(n.nodes[0]->getNodeId(), "Blaat");
  for (auto i = 0; i < 5000; ++i) { n.update(); delay(1); }
  REQUIRE(z == "Blaat");
  REQUIRE(x == 1);
  REQUIRE(y == n.nodes[10]->getNodeId());

  n.nodes[5]->onReceive([&x, &y, &z](auto id, auto msg) {
    ++x;
    y = id;
    z = msg;
  });
  n.nodes[10]->sendBroadcast("Blargh");
  for (auto i = 0; i < 10000; ++i) n.update();
  REQUIRE(z == "Blargh");
  REQUIRE(x == 3);
  REQUIRE(y == n.nodes[10]->getNodeId());
  n.stop();
}

SCENARIO("A unicast ACK reaches the sender before the reverse route converges") {
  Scheduler scheduler;
  boost::asio::io_context io;
  MeshTest sender(&scheduler, 6811, io);
  MeshTest relay(&scheduler, 6812, io);
  MeshTest receiver(&scheduler, 6813, io);
  sender.connect(relay);
  receiver.connect(relay);
  auto tick = [&]() {
    for (auto mesh : {&sender, &relay, &receiver}) mesh->update();
    io.poll();
    delay(1);
  };
  auto started = millis();
  while (millis() - started < 5000 &&
         (!router::findRoute<Connection>(sender, receiver.getNodeId()) ||
          !router::findRoute<Connection>(receiver, sender.getNodeId())))
    tick();

  auto ingress = router::findRoute<Connection>(receiver, sender.getNodeId());
  REQUIRE(ingress);
  REQUIRE(ingress->nodeId == relay.getNodeId());
  REQUIRE(layout::forget(*ingress, sender.getNodeId()));
  REQUIRE_FALSE(router::findRoute<Connection>(receiver, sender.getNodeId()));

  unsigned received = 0;
  receiver.onReceive([&](uint32_t from, TSTRING& msg) {
    REQUIRE(from == sender.getNodeId());
    REQUIRE(msg == "confirm");
    REQUIRE_FALSE(router::findRoute<Connection>(receiver, from));
    ++received;
  });
  unsigned callbacks = 0;
  bool delivered = false;
  REQUIRE(sender.sendSingle(receiver.getNodeId(), "confirm",
      [&](uint32_t from, bool ok, uint32_t) {
        REQUIRE(from == receiver.getNodeId());
        ++callbacks;
        delivered = ok;
      }, 1000));
  started = millis();
  while (millis() - started < 2000 && callbacks == 0) tick();
  REQUIRE(received == 1);
  REQUIRE(callbacks == 1);
  REQUIRE(delivered);
  REQUIRE(sender.pendingAcks() == 0);
  sender.stop();
  receiver.stop();
  relay.stop();
}

SCENARIO("Delivery confirmation works across the mesh") {
  delay(1000);
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  Nodes n(&scheduler, 12, io_service);

  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(10);
  }
  REQUIRE(layout::size(n.nodes[0]->asNodeTree()) == 12);

  // sendSingle with ack: callback fires with delivered=true and a latency
  size_t called = 0;
  bool delivered = false;
  uint32_t ackNode = 0;
  auto sent = n.nodes[10]->sendSingle(
      n.nodes[0]->getNodeId(), "ackMe",
      [&](uint32_t nodeId, bool ok, uint32_t latencyMs) {
        ++called;
        delivered = ok;
        ackNode = nodeId;
      });
  REQUIRE(sent);
  REQUIRE(n.nodes[10]->pendingAcks() == 1);
  for (auto i = 0; i < 5000 && called == 0; ++i) {
    n.update();
    delay(1);
  }
  REQUIRE(called == 1);
  REQUIRE(delivered);
  REQUIRE(ackNode == n.nodes[0]->getNodeId());
  REQUIRE(n.nodes[10]->pendingAcks() == 0);

  // The receiving node does not need an onReceive callback for the ack,
  // but registering one must not break anything either
  n.nodes[2]->onReceive([](uint32_t, std::string) {});
  called = 0;
  sent = n.nodes[10]->sendSingle(
      n.nodes[2]->getNodeId(), "ackMe2",
      [&](uint32_t, bool ok, uint32_t) {
        ++called;
        delivered = ok;
      });
  REQUIRE(sent);
  for (auto i = 0; i < 5000 && called == 0; ++i) {
    n.update();
    delay(1);
  }
  REQUIRE(called == 1);
  REQUIRE(delivered);

  // sendSingle with ack to an unknown node fails upfront, no callback
  called = 0;
  sent = n.nodes[10]->sendSingle(
      12345678, "void", [&](uint32_t, bool, uint32_t) { ++called; });
  REQUIRE(!sent);
  REQUIRE(n.nodes[10]->pendingAcks() == 0);
  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(1);
  }
  REQUIRE(called == 0);

  // Broadcast with ack: one callback per node in the mesh
  size_t okCount = 0;
  size_t failCount = 0;
  sent = n.nodes[3]->sendBroadcast(
      "toAll", false, [&](uint32_t, bool ok, uint32_t) {
        if (ok)
          ++okCount;
        else
          ++failCount;
      });
  REQUIRE(sent);
  REQUIRE(n.nodes[3]->pendingAcks() == 1);
  for (auto i = 0; i < 10000 && okCount + failCount < 11; ++i) {
    n.update();
    delay(1);
  }
  REQUIRE(okCount == 11);
  REQUIRE(failCount == 0);
  REQUIRE(n.nodes[3]->pendingAcks() == 0);

  n.stop();
}

SCENARIO("Time sync works") {
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  auto dim = runif(8, 15);
  Nodes n(&scheduler, dim, io_service);

  int diff = 0;
  for (size_t i = 0; i < n.size() - 1; ++i) {
    diff += std::abs((int)n.nodes[0]->getNodeTime() -
                     (int)n.nodes[i + 1]->getNodeTime());
  }
  REQUIRE(diff / n.size() > 10000);

  for (auto i = 0; i < 10000; ++i) {
    n.update();
    delay(10);
  }
  diff = 0;
  for (size_t i = 0; i < n.size() - 1; ++i) {
    diff += std::abs((int)n.nodes[0]->getNodeTime() -
                     (int)n.nodes[i + 1]->getNodeTime());
  }
  REQUIRE(diff / n.size() < 10000);
  n.stop();
}

SCENARIO("Rooting works") {
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  auto dim = runif(8, 15);
  Nodes n(&scheduler, dim, io_service);

  n.nodes[5]->setRoot(true);
  REQUIRE(n.nodes[5]->isRoot());
  REQUIRE(layout::isRooted(n.nodes[5]->asNodeTree()));

  for (auto i = 0; i < 10000; ++i) {
    n.update();
    delay(10);
  }

  for (auto &&node : n.nodes) {
    REQUIRE(layout::isRooted(node->asNodeTree()));
    if (n.nodes[5]->getNodeId() == node->getNodeId()) {
      REQUIRE(node->isRoot());
    } else {
      REQUIRE(!node->isRoot());
    }
  }

  n.stop();
}

SCENARIO("Network loops are detected") {
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  MeshTest mesh1(&scheduler, 6841, io_service);
  MeshTest mesh2(&scheduler, 6842, io_service);
  MeshTest mesh3(&scheduler, 6843, io_service);
  MeshTest mesh4(&scheduler, 6844, io_service);
  MeshTest mesh5(&scheduler, 6845, io_service);

  mesh1.connect(mesh5);
  mesh2.connect(mesh1);
  mesh3.connect(mesh2);
  mesh4.connect(mesh3);
  mesh5.connect(mesh4);

  for (auto i = 0; i < 10000; ++i) {
    mesh1.update();
    io_service.poll();
    mesh2.update();
    io_service.poll();
    mesh3.update();
    io_service.poll();
    mesh4.update();
    io_service.poll();
    mesh5.update();
    io_service.poll();
    delay(10);
  }

  // Looped network, should break up so it can reform
  REQUIRE(layout::size(mesh1.asNodeTree()) < 5);
  REQUIRE(layout::size(mesh2.asNodeTree()) < 5);
  REQUIRE(layout::size(mesh3.asNodeTree()) < 5);
  REQUIRE(layout::size(mesh4.asNodeTree()) < 5);
  REQUIRE(layout::size(mesh5.asNodeTree()) < 5);

  mesh1.stop();
  mesh2.stop();
  mesh3.stop();
  mesh4.stop();
  mesh5.stop();
}

SCENARIO("Disconnects are detected and forwarded") {
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  auto dim = runif(10, 15);
  Nodes n(&scheduler, dim, io_service);

  // Dummy task. This can catch mistaken use of the scheduler
  Task dummyT;
  int y = 0;
  dummyT.set(TASK_MILLISECOND, TASK_FOREVER, [&y]() { ++y; });
  scheduler.addTask(dummyT);
  dummyT.enable();

  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(10);
  }

  for (auto &&node : n.nodes) {
    REQUIRE(layout::size(node->asNodeTree()) == dim);
  }

  int x = 0;
  n.nodes[5]->onChangedConnections([&x]() { ++x; });

  n.nodes[5]->onDroppedConnection([&x](auto nodeId) { ++x; });

  n.nodes[dim - 1]->onChangedConnections([&x]() { ++x; });

  auto no = n.nodes[5]->subs.size();
  REQUIRE(no > 0);

  auto ptr = (*n.nodes[5]->subs.begin());

  (*n.nodes[5]->subs.begin())->close();
  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(10);
  }

  REQUIRE(n.nodes[5]->subs.size() == no - 1);
  REQUIRE(ptr.use_count() == 1);
  ptr = NULL;

  REQUIRE(x == 3);

  for (auto &&node : n.nodes) {
    REQUIRE(layout::size(node->asNodeTree()) < dim);
  }

  n.stop();
  REQUIRE(y > 0);
}

SCENARIO("Disconnects don't lead to crashes") {
  using namespace logger;
  Log.setLogLevel(ERROR);

  Scheduler scheduler;
  boost::asio::io_context io_service;
  auto dim = runif(10, 15);
  Nodes n(&scheduler, dim, io_service);

  // Dummy task. This can catch mistaken use of the scheduler
  Task dummyT;
  int y = 0;
  dummyT.set(TASK_MILLISECOND, TASK_FOREVER, [&y]() { ++y; });
  scheduler.addTask(dummyT);
  dummyT.enable();

  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(10);
  }

  for (auto &&node : n.nodes) {
    REQUIRE(layout::size(node->asNodeTree()) == dim);
  }

  int x = 0;
  n.nodes[5]->onChangedConnections([&x]() { ++x; });

  n.nodes[5]->onDroppedConnection([&x](auto nodeId) { ++x; });

  n.nodes[dim - 1]->onChangedConnections([&x]() { ++x; });

  auto no = n.nodes[5]->subs.size();
  REQUIRE(no > 0);

  auto ptr = (*n.nodes[5]->subs.begin());

  (*n.nodes[5]->subs.begin())->close();
  for (auto i = 0; i < 10; ++i) {
    io_service.poll();
  }
  n.update();
  for (auto i = 0; i < 10; ++i) {
    io_service.poll();
  }
  for (auto i = 0; i < 1000; ++i) {
    n.update();
    delay(10);
  }

  REQUIRE(n.nodes[5]->subs.size() == no - 1);
  REQUIRE(ptr.use_count() == 1);
  ptr = NULL;

  REQUIRE(x == 3);

  for (auto &&node : n.nodes) {
    REQUIRE(layout::size(node->asNodeTree()) < dim);
  }

  n.stop();
  REQUIRE(y > 0);
}

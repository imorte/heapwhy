// A small service with a classic problem: nothing leaks, yet memory only grows.
// Build with: g++ -g -O2 orders.cpp -o orders
#include <unistd.h>

#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct Order {
  int id;
  double price;
  std::string symbol;
};

struct Session {
  std::string user;
  std::vector<Order> history;  // grows for as long as the session exists
};

struct Service {
  std::unordered_map<int, std::shared_ptr<Session>> sessions;  // nobody removes old ones
  std::map<int, std::weak_ptr<Session>> recent;                // merely observes
};

int main() {
  Service service;
  for (int i = 0; i < 20000; ++i) {
    auto session = std::make_shared<Session>();
    session->user = "customer-" + std::to_string(i) + "@example.com";
    for (int k = 0; k < 20; ++k) session->history.push_back({k, k * 1.5, "ACME"});
    service.sessions[i] = session;
    if (i % 100 == 0) service.recent[i] = session;
  }
  std::printf("pid %d is ready\n", getpid());
  std::fflush(stdout);
  pause();
}

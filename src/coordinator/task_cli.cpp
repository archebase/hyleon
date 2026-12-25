#include <array>
#include <cstdint>
#include <exception>
#include <iostream>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "coordinator/task_store.hpp"

namespace {

std::string Option(const std::vector<std::string>& args, const std::string& name,
                   const std::string& fallback = "") {
  for (std::size_t index = 1; index + 1 < args.size(); ++index) {
    if (args[index] == name) {
      return args[index + 1];
    }
  }
  return fallback;
}

std::string NewTaskId() {
  std::random_device device;
  std::mt19937_64 generator(device());
  static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string id;
  id.reserve(32);
  for (int word = 0; word < 2; ++word) {
    std::uint64_t value = generator();
    for (int nibble = 0; nibble < 16; ++nibble) {
      id.push_back(kHex.at(static_cast<std::size_t>(value & 0x0fU)));
      value >>= 4U;
    }
  }
  return id;
}

}

int main(int argc, char** argv) {
  try {
    const std::span<char*> raw(argv, static_cast<std::size_t>(argc));
    std::vector<std::string> args;
    args.reserve(raw.size());
    for (std::size_t index = 1; index < raw.size(); ++index) {
      args.emplace_back(raw[index]);
    }
    if (args.empty()) {
      std::cerr << "usage: hyleon-task submit|get|cancel --dsn DSN ...\n";
      return 2;
    }
    const std::string command = args[0];
    const std::string dsn = Option(args, "--dsn");
    if (dsn.empty()) {
      throw std::runtime_error("--dsn is required");
    }
    hyleon::coordinator::TaskStore store(dsn);
    store.Initialize();
    if (command == "submit") {
      hyleon::coordinator::TaskRecord task;
      task.task_id = NewTaskId();
      task.task_type = Option(args, "--task-type");
      task.payload = Option(args, "--payload");
      task.output_prefix =
          Option(args, "--output-prefix", "/tmp/hyleon-tasks/" + task.task_id + "/");
      task.state = hyleon::coordinator::TaskState::Queued;
      task.attempt = 1;
      store.CreateTask(task);
      std::cout << "task_id=" << task.task_id << "\n";
      return 0;
    }
    if (command == "get") {
      const auto task = store.GetTask(Option(args, "--task-id"));
      if (!task.has_value()) {
        throw std::runtime_error("task not found");
      }
      std::cout << "task_id=" << task->task_id
                << "\nstate=" << hyleon::coordinator::TaskStateName(task->state)
                << "\nattempt=" << task->attempt << "\nresult_uri=" << task->result_uri
                << "\nworker_pod=" << task->worker_pod << "\nerror_message=" << task->error_message
                << "\n";
      return 0;
    }
    if (command == "cancel") {
      const auto task = store.CancelTask(Option(args, "--task-id"), Option(args, "--reason"));
      std::cout << "accepted=" << (task.has_value() ? "true" : "false") << "\n";
      return 0;
    }
    throw std::runtime_error("unknown command: " + command);
  } catch (const std::exception& error) {
    std::cerr << "hyleon-task: " << error.what() << "\n";
    return 1;
  }
}

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#include "ApiServer.hpp"
#include "ConfigManager.hpp"
#include "Logger.hpp"
#include "SortingController.hpp"

namespace {

std::atomic_bool shutdownRequested{false};

static_assert(std::atomic_bool::is_always_lock_free,
              "Termination signal handling requires lock-free atomic_bool.");

}  // namespace

int main(int argc, char* argv[]) {
  std::filesystem::path dataDirectory;
  std::filesystem::path configPath = "../config/config.json";
  std::filesystem::path logPath = "../logs/blaze.log";

  if (argc != 1) {
    if (argc != 3 || std::string(argv[1]) != "--data-dir") {
      std::cerr << "Usage: Blaze [--data-dir <absolute-path>]\n";
      return 1;
    }

    dataDirectory = argv[2];

    if (!dataDirectory.is_absolute()) {
      std::cerr << "Data directory must be an absolute path\n";
      return 1;
    }

    configPath = dataDirectory / "config" / "config.json";
    logPath = dataDirectory / "logs" / "blaze.log";
  }

  Logger logger(logPath);

  ConfigManager configManager(configPath, logger);

  if (!logger.initialize()) {
    std::cerr << "Failed to initialize Blaze logger\n";
    return 1;
  }

  if (!configManager.initialize()) {
    std::cerr << "Config initialization failed\n";
    return 1;
  }

  auto& config = configManager.getConfig();

  if (!dataDirectory.empty() && config.databasePath.is_relative()) {
    config.databasePath = dataDirectory / config.databasePath;
  }

  const bool noFolders = config.sourceFolder.empty() && config.destinationFolder.empty();

  const bool valid = noFolders ? configManager.validateSettings() : configManager.validate();

  if (!valid) {
    std::cerr << "Invalid configuration\n";
    return 1;
  }

  SortingController sortingController(configManager.getConfig(), logger);

  ApiServer apiServer(configManager, sortingController);

  constexpr std::uint16_t port = 8080;

  std::cout << "Blaze API server starting on http://127.0.0.1:" << port << '\n';

  std::atomic_bool serverReady{false};
  std::atomic_bool serverFinished{false};
  const auto requestShutdown = [] { shutdownRequested.store(true); };
  drogon::app().setIntSignalHandler(requestShutdown);
  drogon::app().setTermSignalHandler(requestShutdown);
  drogon::app().registerBeginningAdvice([&serverReady] { serverReady.store(true); });

  std::thread shutdownThread([&] {
    while (!serverFinished.load()) {
      if (shutdownRequested.load() || apiServer.isShutdownRequested()) {
        while (!serverReady.load() && !serverFinished.load()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        if (serverReady.load()) {
          if (sortingController.getStatus() == SortingStatus::Running) {
            sortingController.requestCancellation();
          }

          while (!serverFinished.load()) {
            const SortingStatus status = sortingController.getStatus();
            if (status != SortingStatus::Running && status != SortingStatus::Cancelling) {
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }

          if (serverFinished.load()) {
            return;
          }

          apiServer.shutdown();
        }
        return;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  apiServer.start("127.0.0.1", port);
  serverFinished.store(true);
  shutdownThread.join();

  return 0;
}

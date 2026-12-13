#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>

namespace {

class StartupTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "blaze_startup_test_XXXXXX").string();
    char* directory = ::mkdtemp(pattern.data());
    ASSERT_NE(directory, nullptr);
    testDirectory_ = directory;
    std::filesystem::create_directories(testDirectory_ / "runtime");
    std::filesystem::create_directories(testDirectory_ / "config");
  }

  void TearDown() override {
    if (child_ > 0) {
      if (!waitForExit(std::chrono::milliseconds(0))) {
        if (child_ > 0) {
          EXPECT_EQ(::kill(child_, SIGTERM), 0);
          if (!waitForExit(std::chrono::seconds(5)) && child_ > 0) {
            ADD_FAILURE() << "Backend did not exit after SIGTERM";
            EXPECT_EQ(::kill(child_, SIGKILL), 0);
            EXPECT_TRUE(waitForExit(std::chrono::seconds(5)).has_value());
          }
        }
      }
    }

    if (!testDirectory_.empty()) {
      std::error_code error;
      std::filesystem::remove_all(testDirectory_, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  void writeConfig(const std::filesystem::path& path, const nlohmann::json& config) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path);
    ASSERT_TRUE(file.is_open());
    file << config.dump();
    file.close();
    ASSERT_TRUE(file.good());
  }

  void startBackend(const char* option = nullptr, const char* value = nullptr) {
    child_ = ::fork();
    ASSERT_GE(child_, 0);
    if (child_ == 0) {
      if (::chdir((testDirectory_ / "runtime").c_str()) != 0) {
        ::perror("chdir");
        ::_exit(127);
      }
      ::execl(BLAZE_EXECUTABLE, BLAZE_EXECUTABLE, option, value, static_cast<char*>(nullptr));
      ::perror("execl");
      ::_exit(127);
    }
  }

  std::optional<int> waitForExit(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
      int status = 0;
      const pid_t result = ::waitpid(child_, &status, WNOHANG);
      if (result == child_) {
        child_ = -1;
        return status;
      }
      if (result < 0 && errno != EINTR) {
        ADD_FAILURE() << "waitpid failed, errno=" << errno;
        child_ = -1;
        return std::nullopt;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    return std::nullopt;
  }

  void assertPortAvailable() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    int reuse = 1;
    const int reuseResult = ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (reuseResult != 0) {
      const int socketError = errno;
      ::close(fd);
      FAIL() << "setsockopt failed, errno=" << socketError;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(8080);
    const int result = ::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    const int bindError = errno;
    EXPECT_EQ(::close(fd), 0);
    ASSERT_EQ(result, 0) << "Port 8080 must be free; bind errno=" << bindError;
  }

  std::optional<nlohmann::json> readConfig() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      ADD_FAILURE() << "socket failed, errno=" << errno;
      return std::nullopt;
    }
    timeval timeout{1, 0};
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
      ADD_FAILURE() << "setsockopt failed, errno=" << errno;
      ::close(fd);
      return std::nullopt;
    }
#ifdef SO_NOSIGPIPE
    int noSigpipe = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigpipe, sizeof(noSigpipe)) != 0) {
      ADD_FAILURE() << "setsockopt failed, errno=" << errno;
      ::close(fd);
      return std::nullopt;
    }
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(8080);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      ::close(fd);
      return std::nullopt;
    }

    const std::string request =
        "GET /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    const auto sent = ::send(fd, request.data(), request.size(), flags);
    if (sent != static_cast<ssize_t>(request.size())) {
      ADD_FAILURE() << "Failed to send configuration request";
      ::close(fd);
      return std::nullopt;
    }

    std::string response;
    char buffer[4096];
    ssize_t received;
    while ((received = ::recv(fd, buffer, sizeof(buffer), 0)) > 0) {
      response.append(buffer, static_cast<std::size_t>(received));
    }
    const int receiveError = errno;
    ::close(fd);
    if (received < 0) {
      ADD_FAILURE() << "Failed to receive configuration response, errno=" << receiveError;
      return std::nullopt;
    }
    const auto body = response.find("\r\n\r\n");
    if (response.find("HTTP/1.1 200") != 0 || body == std::string::npos) {
      ADD_FAILURE() << "Unexpected configuration response: " << response;
      return std::nullopt;
    }
    const auto config = nlohmann::json::parse(response.substr(body + 4), nullptr, false);
    if (config.is_discarded()) {
      ADD_FAILURE() << "Invalid configuration response JSON";
      return std::nullopt;
    }
    return config;
  }

  std::optional<nlohmann::json> waitForConfig() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      if (waitForExit(std::chrono::milliseconds(0))) {
        ADD_FAILURE() << "Backend exited before becoming ready";
        return std::nullopt;
      }
      if (child_ < 0) {
        return std::nullopt;
      }
      if (auto config = readConfig()) {
        return config;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ADD_FAILURE() << "Backend did not become ready";
    return std::nullopt;
  }

  std::optional<std::string> postRequest(const std::string& path) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      ADD_FAILURE() << "socket failed, errno=" << errno;
      return std::nullopt;
    }
    timeval timeout{1, 0};
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
      ADD_FAILURE() << "setsockopt failed, errno=" << errno;
      ::close(fd);
      return std::nullopt;
    }
#ifdef SO_NOSIGPIPE
    int noSigpipe = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigpipe, sizeof(noSigpipe)) != 0) {
      ADD_FAILURE() << "setsockopt failed, errno=" << errno;
      ::close(fd);
      return std::nullopt;
    }
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(8080);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
      ADD_FAILURE() << "connect failed, errno=" << errno;
      ::close(fd);
      return std::nullopt;
    }

    const std::string request = "POST " + path +
                                " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
                                "Content-Length: 0\r\n\r\n";
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    const auto sent = ::send(fd, request.data(), request.size(), flags);
    if (sent != static_cast<ssize_t>(request.size())) {
      ADD_FAILURE() << "Failed to send sorting request";
      ::close(fd);
      return std::nullopt;
    }

    std::string response;
    char buffer[4096];
    ssize_t received;
    while ((received = ::recv(fd, buffer, sizeof(buffer), 0)) > 0) {
      response.append(buffer, static_cast<std::size_t>(received));
    }
    const int receiveError = errno;
    ::close(fd);
    if (received < 0) {
      ADD_FAILURE() << "Failed to receive sorting response, errno=" << receiveError;
      return std::nullopt;
    }
    return response;
  }

  std::optional<std::string> startSorting() {
    return postRequest("/api/sorting/start");
  }

  bool waitForFile(const std::filesystem::path& path) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!std::filesystem::exists(path) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return std::filesystem::exists(path);
  }

  void expectStartupFailure() {
    startBackend();
    ASSERT_FALSE(HasFatalFailure());
    const auto status = waitForExit(std::chrono::seconds(5));
    ASSERT_TRUE(status.has_value()) << "Backend did not reject configuration";
    ASSERT_TRUE(WIFEXITED(*status));
    EXPECT_EQ(WEXITSTATUS(*status), 1);
  }

  std::filesystem::path testDirectory_;
  pid_t child_ = -1;
};

TEST_F(StartupTest, StartsWithoutConfiguredFolders) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());
  startBackend();
  ASSERT_FALSE(HasFatalFailure());

  const auto config = waitForConfig();
  ASSERT_TRUE(config.has_value());
  EXPECT_EQ((*config)["sourceFolder"], "");
  EXPECT_EQ((*config)["destinationFolder"], "");
}

TEST_F(StartupTest, ShutdownRequestExitsBackendCleanly) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());
  startBackend();
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_TRUE(waitForConfig().has_value());

  const auto response = postRequest("/api/shutdown");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->find("HTTP/1.1 202"), 0);

  const auto status = waitForExit(std::chrono::seconds(5));
  ASSERT_TRUE(status.has_value()) << "Backend did not exit after shutdown request";
  ASSERT_TRUE(WIFEXITED(*status));
  EXPECT_EQ(WEXITSTATUS(*status), 0);
}

TEST_F(StartupTest, StartsWithAbsoluteDataDirectory) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());

  const auto dataDirectory = std::filesystem::absolute(testDirectory_ / "app-data");
  startBackend("--data-dir", dataDirectory.c_str());
  ASSERT_FALSE(HasFatalFailure());

  const auto config = waitForConfig();
  ASSERT_TRUE(config.has_value());
  EXPECT_TRUE(std::filesystem::exists(dataDirectory / "config" / "config.json"));
  EXPECT_TRUE(std::filesystem::exists(dataDirectory / "logs" / "blaze.log"));
  EXPECT_FALSE(std::filesystem::exists(testDirectory_ / "config" / "config.json"));
}

TEST_F(StartupTest, StartsWithConfiguredFoldersInDataDirectory) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());

  const auto dataDirectory = std::filesystem::absolute(testDirectory_ / "app-data");
  const auto source = testDirectory_ / "source";
  const auto destination = testDirectory_ / "destination";
  std::filesystem::create_directories(source);
  writeConfig(dataDirectory / "config" / "config.json",
              {{"sourceFolder", source.string()},
               {"destinationFolder", destination.string()},
               {"maxThreads", 4}});

  startBackend("--data-dir", dataDirectory.c_str());
  ASSERT_FALSE(HasFatalFailure());

  const auto config = waitForConfig();
  ASSERT_TRUE(config.has_value());
  EXPECT_EQ((*config)["sourceFolder"], source.string());
  EXPECT_EQ((*config)["destinationFolder"], destination.string());
}

TEST_F(StartupTest, CreatesDefaultDatabaseInsideDataDirectoryWhenSortingStarts) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());

  const auto dataDirectory = std::filesystem::absolute(testDirectory_ / "app-data");
  const auto source = testDirectory_ / "source";
  const auto destination = testDirectory_ / "destination";
  std::filesystem::create_directories(source);
  writeConfig(dataDirectory / "config" / "config.json",
              {{"sourceFolder", source.string()},
               {"destinationFolder", destination.string()},
               {"maxThreads", 4}});

  startBackend("--data-dir", dataDirectory.c_str());
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_TRUE(waitForConfig().has_value());

  const auto response = startSorting();
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->find("HTTP/1.1 200"), 0);

  const auto databasePath = dataDirectory / "database" / "blaze.db";
  EXPECT_TRUE(waitForFile(databasePath))
      << "Expected sorting to create the database under --data-dir";
}

TEST_F(StartupTest, PreservesAbsoluteDatabasePathWithDataDirectory) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());

  const auto dataDirectory = std::filesystem::absolute(testDirectory_ / "app-data");
  const auto source = testDirectory_ / "source";
  const auto destination = testDirectory_ / "destination";
  const auto databasePath = testDirectory_ / "custom-database" / "blaze.db";
  std::filesystem::create_directories(source);
  writeConfig(dataDirectory / "config" / "config.json",
              {{"sourceFolder", source.string()},
               {"destinationFolder", destination.string()},
               {"databasePath", databasePath.string()},
               {"maxThreads", 4}});

  startBackend("--data-dir", dataDirectory.c_str());
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_TRUE(waitForConfig().has_value());

  const auto response = startSorting();
  ASSERT_TRUE(response.has_value());
  ASSERT_EQ(response->find("HTTP/1.1 200"), 0);

  EXPECT_TRUE(waitForFile(databasePath));
  EXPECT_FALSE(std::filesystem::exists(dataDirectory / "custom-database" / "blaze.db"));
}

TEST_F(StartupTest, PreservesLegacyRelativeDatabasePathWithoutDataDirectory) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());

  const auto source = testDirectory_ / "source";
  std::filesystem::create_directories(source);
  writeConfig(testDirectory_ / "config" / "config.json",
              {{"sourceFolder", source.string()},
               {"destinationFolder", (testDirectory_ / "destination").string()},
               {"maxThreads", 4}});

  startBackend();
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_TRUE(waitForConfig().has_value());

  const auto response = startSorting();
  ASSERT_TRUE(response.has_value());
  ASSERT_EQ(response->find("HTTP/1.1 200"), 0);

  const auto databasePath = testDirectory_ / "runtime" / "database" / "blaze.db";
  EXPECT_TRUE(waitForFile(databasePath));
}

TEST_F(StartupTest, StartsWithValidConfiguration) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());
  const auto source = testDirectory_ / "source";
  std::filesystem::create_directories(source);
  writeConfig(testDirectory_ / "config" / "config.json",
              {{"sourceFolder", source.string()},
               {"destinationFolder", (testDirectory_ / "destination").string()},
               {"maxThreads", 4}});
  ASSERT_FALSE(HasFatalFailure());
  startBackend();
  ASSERT_FALSE(HasFatalFailure());

  const auto config = waitForConfig();
  ASSERT_TRUE(config.has_value());
  EXPECT_EQ((*config)["sourceFolder"], source.string());
}

TEST_F(StartupTest, RejectsPartiallyConfiguredFolders) {
  writeConfig(testDirectory_ / "config" / "config.json",
              {{"sourceFolder", ""}, {"destinationFolder", "destination"}, {"maxThreads", 4}});
  ASSERT_FALSE(HasFatalFailure());
  expectStartupFailure();
}

TEST_F(StartupTest, RejectsMissingDestinationForConfiguredSource) {
  const auto source = testDirectory_ / "source";
  std::filesystem::create_directories(source);
  writeConfig(testDirectory_ / "config" / "config.json",
              {{"sourceFolder", source.string()}, {"destinationFolder", ""}, {"maxThreads", 4}});
  ASSERT_FALSE(HasFatalFailure());
  expectStartupFailure();
}

TEST_F(StartupTest, RejectsNonexistentConfiguredSource) {
  writeConfig(testDirectory_ / "config" / "config.json",
              {{"sourceFolder", (testDirectory_ / "missing_source").string()},
               {"destinationFolder", (testDirectory_ / "destination").string()},
               {"maxThreads", 4}});
  ASSERT_FALSE(HasFatalFailure());
  expectStartupFailure();
}

TEST_F(StartupTest, RejectsInvalidSettingsWithoutFolders) {
  writeConfig(testDirectory_ / "config" / "config.json",
              {{"sourceFolder", ""}, {"destinationFolder", ""}, {"maxThreads", 0}});
  ASSERT_FALSE(HasFatalFailure());
  expectStartupFailure();
}

TEST_F(StartupTest, RejectsRelativeDataDirectory) {
  assertPortAvailable();
  ASSERT_FALSE(HasFatalFailure());
  startBackend("--data-dir", "relative/path");
  ASSERT_FALSE(HasFatalFailure());

  const auto status = waitForExit(std::chrono::seconds(2));
  ASSERT_TRUE(status.has_value()) << "Backend did not reject the relative data directory";
  ASSERT_TRUE(WIFEXITED(*status));
  EXPECT_EQ(WEXITSTATUS(*status), 1);
  EXPECT_FALSE(std::filesystem::exists(testDirectory_ / "config" / "config.json"));
}

TEST_F(StartupTest, RejectsMalformedConfiguration) {
  std::ofstream file(testDirectory_ / "config" / "config.json");
  ASSERT_TRUE(file.is_open());
  file << "{invalid json";
  file.close();
  ASSERT_TRUE(file.good());
  expectStartupFailure();
}

}  // namespace

/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef PLUGINS_COMMON_CURL_CLIENT_TEST_LOCAL_HTTP_SERVER_H_
#define PLUGINS_COMMON_CURL_CLIENT_TEST_LOCAL_HTTP_SERVER_H_

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// A small HTTP/1.1 server on 127.0.0.1 for the client's tests, standing in
// for the httpbin.org endpoints they used.  The tests ran against the live
// service, and its rate limits and 502s failed them at random (#145); this
// answers the same requests with no network.  Connections are kept alive, and
// the number accepted is counted, so a test can tell a reused connection from
// a new one.
class LocalHttpServer {
 public:
  LocalHttpServer() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // any free port
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
            0 ||
        ::listen(listen_fd_, 64) != 0) {
      std::abort();
    }
    socklen_t len = sizeof(addr);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    acceptor_ = std::thread([this] { Accept(); });
  }

  ~LocalHttpServer() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      for (const int fd : client_fds_) {
        ::shutdown(fd, SHUT_RDWR);
      }
    }
    stop_cv_.notify_all();
    ::shutdown(listen_fd_, SHUT_RDWR);
    ::close(listen_fd_);
    acceptor_.join();
    for (auto& t : workers_) {
      t.join();
    }
  }

  LocalHttpServer(const LocalHttpServer&) = delete;
  LocalHttpServer& operator=(const LocalHttpServer&) = delete;

  [[nodiscard]] std::string Url(const std::string& path) const {
    return "http://127.0.0.1:" + std::to_string(port_) + path;
  }

  // Connections accepted so far.
  [[nodiscard]] int Connections() const { return connections_.load(); }

 private:
  struct Request {
    std::string method;
    std::string path;  // without the query
    std::string headers;
    std::string body;
  };

  void Accept() {
    while (true) {
      const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        return;  // closed by the destructor
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) {
        ::close(fd);
        return;
      }
      ++connections_;
      client_fds_.push_back(fd);
      workers_.emplace_back([this, fd] { Serve(fd); });
    }
  }

  void Serve(const int fd) {
    std::string buffer;
    Request req;
    while (Read(fd, buffer, req)) {
      if (!Respond(fd, req)) {
        break;
      }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    client_fds_.erase(std::find(client_fds_.begin(), client_fds_.end(), fd));
    ::close(fd);
  }

  // Reads one request from |fd|; |buffer| carries what is left over for the
  // next one on the same connection.
  static bool Read(const int fd, std::string& buffer, Request& req) {
    size_t end;
    while ((end = buffer.find("\r\n\r\n")) == std::string::npos) {
      if (!Fill(fd, buffer)) {
        return false;
      }
    }
    const std::string head = buffer.substr(0, end + 2);
    buffer.erase(0, end + 4);

    const size_t sp1 = head.find(' ');
    const size_t sp2 = head.find(' ', sp1 + 1);
    const size_t eol = head.find("\r\n");
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
      return false;
    }
    req.method = head.substr(0, sp1);
    req.path = head.substr(sp1 + 1, sp2 - sp1 - 1);
    req.path = req.path.substr(0, req.path.find('?'));
    req.headers = head.substr(eol + 2);

    size_t length = 0;
    std::string lower = req.headers;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (const size_t cl = lower.find("content-length:");
        cl != std::string::npos) {
      length = std::strtoul(lower.c_str() + cl + 15, nullptr, 10);
    }
    while (buffer.size() < length) {
      if (!Fill(fd, buffer)) {
        return false;
      }
    }
    req.body = buffer.substr(0, length);
    buffer.erase(0, length);
    return true;
  }

  static bool Fill(const int fd, std::string& buffer) {
    char chunk[16384];
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      return false;
    }
    buffer.append(chunk, static_cast<size_t>(n));
    return true;
  }

  bool Respond(const int fd, const Request& req) {
    int status = 200;
    std::string body;
    std::string extra;

    const auto number_after = [&](const std::string& prefix) {
      return std::atoi(req.path.c_str() + prefix.size());
    };
    const auto method_is = [&](const char* m) {
      if (req.method == m) {
        return true;
      }
      status = 405;
      return false;
    };

    if (req.path == "/get") {
      if (method_is("GET")) {
        body = R"({"method":"GET"})";
      }
    } else if (req.path == "/post" || req.path == "/put" ||
               req.path == "/delete") {
      std::string m = req.path.substr(1);
      std::transform(m.begin(), m.end(), m.begin(),
                     [](unsigned char c) { return std::toupper(c); });
      if (method_is(m.c_str())) {
        body = "{\"method\":\"" + m +
               "\",\"body_length\":" + std::to_string(req.body.size()) + "}";
      }
    } else if (req.path == "/headers") {
      body = req.headers;
    } else if (req.path == "/bearer") {
      if (req.headers.find("Authorization: Bearer ") == std::string::npos) {
        status = 401;
      } else {
        body = R"({"authenticated":true})";
      }
    } else if (req.path.rfind("/status/", 0) == 0) {
      status = number_after("/status/");
    } else if (req.path.rfind("/redirect/", 0) == 0) {
      const int n = number_after("/redirect/");
      status = 302;
      extra = "Location: " +
              (n > 1 ? "/redirect/" + std::to_string(n - 1) : "/get") + "\r\n";
    } else if (req.path.rfind("/delay/", 0) == 0) {
      // Waits, but gives up at once when the server is torn down.
      std::unique_lock<std::mutex> lock(mutex_);
      stop_cv_.wait_for(lock, std::chrono::seconds(number_after("/delay/")),
                        [this] { return stopping_; });
      body = R"({"delayed":true})";
    } else if (req.path.rfind("/bytes/", 0) == 0) {
      body.assign(static_cast<size_t>(number_after("/bytes/")), 'x');
    } else {
      status = 404;
    }

    const std::string response =
        "HTTP/1.1 " + std::to_string(status) + " Test\r\n" +
        "Content-Type: application/json\r\n" + extra +
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    size_t sent = 0;
    while (sent < response.size()) {
      const ssize_t n = ::send(fd, response.data() + sent,
                               response.size() - sent, MSG_NOSIGNAL);
      if (n <= 0) {
        return false;
      }
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::thread acceptor_;
  std::mutex mutex_;
  std::condition_variable stop_cv_;
  bool stopping_ = false;
  std::vector<int> client_fds_;
  std::vector<std::thread> workers_;
  std::atomic<int> connections_{0};
};

#endif  // PLUGINS_COMMON_CURL_CLIENT_TEST_LOCAL_HTTP_SERVER_H_

//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_experiment_server.cpp
//
// Experiment-only process: a fixed-route bustub::replication::HttpServer
// with no Raft/WAL/S3 wiring, so client-side benchmarking and /proc sampling can
// observe the HTTP I/O layer (blocking vs epoll) in isolation.
//
//===----------------------------------------------------------------------===//

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <thread>

#include "replication/http_server.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

using bustub::replication::HttpIoBackend;
using bustub::replication::HttpResponse;
using bustub::replication::HttpServer;
using bustub::replication::HttpServerOptions;

constexpr long long kMinTimeoutMs = 1;
constexpr long long kMaxTimeoutMs = 24LL * 60 * 60 * 1000;  // same clamp as HttpServerOptions

auto CurrentProcessId() -> long {
#if defined(_WIN32)
  return static_cast<long>(::_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

void PrintUsage(const char *program) {
  std::cerr << "usage: " << program << " --port <port> [options]\n"
            << "  --port <port>             loopback port to bind on 127.0.0.1 (1-65535)\n"
            << "  --blob-bytes <N>          body size returned by GET /blob (default 0)\n"
            << "  --backend <name>          auto|blocking|epoll (default auto; Linux auto = epoll)\n"
            << "  --header-timeout-ms <N>   request-header deadline from accept, ms (default 5000)\n"
            << "  --write-timeout-ms <N>    response write deadline from queueing, ms (default 5000)\n"
            << "  --max-connections <N>     tracked connections; excess get a short 503 (default 128)\n"
            << "  --max-output-bytes <N>    max queued response bytes per connection (default 262144; 0 = 503)\n"
            << "  --handler-threads <N>     epoll handler workers; 0 = inline on event loop (default 0)\n"
            << "  --max-pending-handler-tasks <N>  pending handler queue bound when workers > 0 (default 64)\n";
}

auto ParseUnsigned(const std::string &text, unsigned long long *value) -> bool {
  if (text.empty() || text[0] == '-' || text[0] == '+') {
    return false;
  }
  errno = 0;
  char *end = nullptr;
  const unsigned long long parsed = std::strtoull(text.c_str(), &end, 10);
  if (errno == ERANGE || end == text.c_str() || *end != '\0') {
    return false;
  }
  *value = parsed;
  return true;
}

auto ParseBackend(const std::string &text, HttpIoBackend *backend) -> bool {
  if (text == "auto") {
    *backend = HttpIoBackend::kAuto;
  } else if (text == "blocking") {
    *backend = HttpIoBackend::kBlocking;
  } else if (text == "epoll") {
    *backend = HttpIoBackend::kEpoll;
  } else {
    return false;
  }
  return true;
}

auto BackendName(HttpIoBackend backend) -> const char * {
  switch (backend) {
    case HttpIoBackend::kAuto:
      return "auto";
    case HttpIoBackend::kBlocking:
      return "blocking";
    case HttpIoBackend::kEpoll:
      return "epoll";
  }
  return "auto";
}

// Parse argv into outputs. Returns 0 on success, 1 after printing help, 2 on bad input.
auto ParseArguments(int argc, char **argv, int *port_out, std::size_t *blob_bytes_out, HttpServerOptions *options_out)
    -> int {
  int port = -1;
  std::size_t blob_bytes = 0;
  HttpServerOptions options;

  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--help" || argument == "-h") {
      PrintUsage(argv[0]);
      return 1;
    }
    const bool is_backend = argument == "--backend";
    const bool is_known = argument == "--port" || argument == "--blob-bytes" || is_backend ||
                          argument == "--header-timeout-ms" || argument == "--write-timeout-ms" ||
                          argument == "--max-connections" || argument == "--max-output-bytes" ||
                          argument == "--handler-threads" || argument == "--max-pending-handler-tasks";
    if (!is_known) {
      std::cerr << "unknown argument: " << argument << "\n";
      PrintUsage(argv[0]);
      return 2;
    }
    if (i + 1 >= argc) {
      std::cerr << "missing value for " << argument << "\n";
      PrintUsage(argv[0]);
      return 2;
    }
    const std::string value = argv[++i];
    if (is_backend) {
      if (!ParseBackend(value, &options.backend)) {
        std::cerr << "invalid value for --backend: " << value << " (expected auto|blocking|epoll)\n";
        return 2;
      }
      continue;
    }

    unsigned long long parsed = 0;
    if (!ParseUnsigned(value, &parsed)) {
      std::cerr << "invalid value for " << argument << ": " << value << "\n";
      return 2;
    }
    if (argument == "--port") {
      if (parsed == 0 || parsed > 65535ULL) {
        std::cerr << "port must be in 1..65535: " << parsed << "\n";
        return 2;
      }
      port = static_cast<int>(parsed);
    } else if (argument == "--blob-bytes") {
      if (parsed > std::numeric_limits<std::size_t>::max()) {
        std::cerr << "blob-bytes is too large for this platform: " << parsed << "\n";
        return 2;
      }
      blob_bytes = static_cast<std::size_t>(parsed);
    } else if (argument == "--header-timeout-ms" || argument == "--write-timeout-ms") {
      if (parsed < static_cast<unsigned long long>(kMinTimeoutMs) ||
          parsed > static_cast<unsigned long long>(kMaxTimeoutMs)) {
        std::cerr << argument << " must be in " << kMinTimeoutMs << ".." << kMaxTimeoutMs << ": " << parsed << "\n";
        return 2;
      }
      if (argument == "--header-timeout-ms") {
        options.header_timeout = std::chrono::milliseconds(static_cast<long long>(parsed));
      } else {
        options.write_timeout = std::chrono::milliseconds(static_cast<long long>(parsed));
      }
    } else if (argument == "--max-connections") {
      if (parsed == 0 || parsed > std::numeric_limits<std::size_t>::max()) {
        std::cerr << "--max-connections must be >= 1: " << parsed << "\n";
        return 2;
      }
      options.max_connections = static_cast<std::size_t>(parsed);
    } else if (argument == "--handler-threads" || argument == "--max-pending-handler-tasks") {
      if (parsed > std::numeric_limits<std::size_t>::max()) {
        std::cerr << argument << " is too large for this platform: " << parsed << "\n";
        return 2;
      }
      if (argument == "--handler-threads") {
        options.handler_threads = static_cast<std::size_t>(parsed);
      } else {
        options.max_pending_handler_tasks = static_cast<std::size_t>(parsed);
      }
    } else {  // --max-output-bytes
      if (parsed > std::numeric_limits<std::size_t>::max()) {
        std::cerr << "--max-output-bytes is too large for this platform: " << parsed << "\n";
        return 2;
      }
      options.max_pending_output_bytes = static_cast<std::size_t>(parsed);
    }
  }

  if (port < 0) {
    std::cerr << "--port is required\n";
    PrintUsage(argv[0]);
    return 2;
  }
  *port_out = port;
  *blob_bytes_out = blob_bytes;
  *options_out = options;
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  int port = -1;
  std::size_t blob_bytes = 0;
  HttpServerOptions options;
  const int parse_result = ParseArguments(argc, argv, &port, &blob_bytes, &options);
  if (parse_result != 0) {
    return parse_result == 1 ? 0 : parse_result;
  }

  // Fixed placeholder text only: intentionally no MetricsRegistry call (I/O isolation).
  const std::string metrics_text =
      "# HELP http_experiment_up Fixed experiment-server liveness marker.\n"
      "# TYPE http_experiment_up gauge\n"
      "http_experiment_up 1\n"
      "# HELP http_experiment_requests_total Fixed placeholder counter (I/O experiment only).\n"
      "# TYPE http_experiment_requests_total counter\n"
      "http_experiment_requests_total 0\n";
  const std::string blob_body(blob_bytes, 'x');

  HttpServer server(port, options);
  server.Route("/healthz", []() { return HttpResponse{200, "ok\n"}; });
  server.Route("/readyz", []() { return HttpResponse{200, "ready\n"}; });
  server.Route("/metrics", [metrics_text]() { return HttpResponse{200, metrics_text}; });
  server.Route("/blob", [blob_body]() { return HttpResponse{200, blob_body}; });

  std::string error;
  if (!server.Start(&error)) {
    std::cerr << "failed to start HttpServer on 127.0.0.1:" << port << ": " << error << "\n";
    return 1;
  }

  // First stdout line stays "READY <port> <pid>" for scripts/linux/http_server_bench.py.
  std::cout << "READY " << port << " " << CurrentProcessId() << std::endl;
  std::cout << "OPTIONS backend=" << BackendName(options.backend)
            << " header_timeout_ms=" << options.header_timeout.count()
            << " write_timeout_ms=" << options.write_timeout.count() << " max_connections=" << options.max_connections
            << " max_output_bytes=" << options.max_pending_output_bytes
            << " handler_threads=" << options.handler_threads
            << " max_pending_handler_tasks=" << options.max_pending_handler_tasks << std::endl;

  // No Raft/WAL or other background work beyond the optional handler pool: wait to be terminated.
  for (;;) {
    std::this_thread::sleep_for(std::chrono::hours(1));
  }
  return 0;
}

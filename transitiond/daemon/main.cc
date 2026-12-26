// SPDX-License-Identifier: LGPL-2.1-or-later
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "bounded_queue.h"
#include "config.h"
#include "file_descriptor.h"
#include "inflight.h"
#include "json_line.h"
#include "log_sink.h"
#include "metrics.h"
#include "sal_backend.h"
#include "signals.h"
#include "socket_io.h"
#include "stop_signal.h"
#include "tiering/transition.h"
#include "tiering/transition_protocol.h"

namespace rgw::tier::transition {

namespace {

constexpr auto kShutdownCleanupBudget = std::chrono::seconds(10);
constexpr auto kForcedLogFlush = std::chrono::milliseconds(200);
constexpr auto kCleanLogFlush = std::chrono::seconds(2);

bool send_encoded_response(int fd, const tiering::TransitionResponse& resp, int timeout_ms,
                           size_t worker_id, bool* encode_failed = nullptr) {
  auto frame = tiering::encode_transition_response(resp);
  if (!frame) {
    if (encode_failed != nullptr) {
      *encode_failed = true;
    }
    std::cerr << "rgw-tier-transitiond[w" << worker_id
              << "]: response encode failed: " << frame.error().message << std::endl;
    tiering::TransitionResponse fallback{
        .outcome = tiering::TransitionOutcome::kInternalError,
        .error_code = -EIO,
        .snapshot = std::nullopt,
        .duration_us = resp.duration_us,
        .job_id = resp.job_id,
        .message = "response encode failed",
    };
    frame = tiering::encode_transition_response(fallback);
    if (!frame) {
      fallback.job_id.clear();
      frame = tiering::encode_transition_response(fallback);
    }
    if (!frame) {
      return false;
    }
  }
  const auto write_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  return write_all(fd, reinterpret_cast<const uint8_t*>(frame->data()), frame->size(),
                   write_deadline) >= 0;
}

void reject_shutdown(int client_fd, Metrics& metrics) {
  metrics.shutting_down_replies.fetch_add(1, std::memory_order_relaxed);
  tiering::TransitionResponse resp;
  resp.outcome = tiering::TransitionOutcome::kShuttingDown;
  resp.error_code = -ESHUTDOWN;
  resp.job_id = "";
  resp.message = "daemon is shutting down";
  if (auto frame = tiering::encode_transition_response(resp)) {
    send(client_fd, frame->data(), frame->size(), MSG_DONTWAIT | MSG_NOSIGNAL);
  }
}

void handle_connection(int fd, size_t worker_id, SalContext& sal_ctx, const Config& cfg,
                       InflightSet& inflight, std::stop_token stop, Metrics& metrics,
                       LogSink& log_sink) {
  // Request read deadline starts immediately after dequeue
  // and is shared across both header and payload frames.
  const auto read_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg.request_read_timeout_ms);

  // Read 12-byte header
  std::array<uint8_t, tiering::kTransitionHeaderSize> hdr_buf{};
  ssize_t n = read_exact(fd, hdr_buf.data(), hdr_buf.size(), read_deadline);
  if (n == -ETIMEDOUT) {
    metrics.requests_timed_out.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (n <= 0) {
    metrics.requests_truncated.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const auto hdr = tiering::decode_transition_header(std::as_bytes(std::span{hdr_buf}));
  if (!hdr || (hdr->msg_type != tiering::kTransitionMsgDiscover &&
               hdr->msg_type != tiering::kTransitionMsgTransition)) {
    metrics.requests_invalid.fetch_add(1, std::memory_order_relaxed);
    const std::string reason = hdr ? "invalid request message type" : hdr.error().message;
    tiering::TransitionResponse err_resp;
    err_resp.outcome = tiering::TransitionOutcome::kInvalidRequest;
    err_resp.error_code = -EINVAL;
    err_resp.job_id = "";
    err_resp.message = "header validation failed: " + reason;
    (void)send_encoded_response(fd, err_resp, cfg.response_write_timeout_ms, worker_id);
    return;
  }

  // Read request payload with the SAME read_deadline
  std::vector<uint8_t> frame_buf(tiering::kTransitionHeaderSize + hdr->payload_len);
  std::memcpy(frame_buf.data(), hdr_buf.data(), tiering::kTransitionHeaderSize);
  n = read_exact(fd, frame_buf.data() + tiering::kTransitionHeaderSize, hdr->payload_len,
                 read_deadline);
  if (n == -ETIMEDOUT) {
    metrics.requests_timed_out.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (n <= 0) {
    metrics.requests_truncated.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const auto decoded = tiering::decode_transition_request(std::as_bytes(std::span{frame_buf}));
  if (!decoded) {
    metrics.requests_invalid.fetch_add(1, std::memory_order_relaxed);
    tiering::TransitionResponse err_resp;
    err_resp.outcome = tiering::TransitionOutcome::kInvalidRequest;
    err_resp.error_code = -EINVAL;
    err_resp.job_id = "";
    err_resp.message = "request decode failed: " + decoded.error().message;
    (void)send_encoded_response(fd, err_resp, cfg.response_write_timeout_ms, worker_id);
    return;
  }

  const tiering::TransitionOp op = decoded->op;
  const tiering::TransitionRequest& req = decoded->request;
  tiering::TransitionResponse resp;
  std::string decision;
  LookupTrace trace;
  TransitionPhases phases;
  uint64_t discover_duration_us = 0;
  try {
    if (op == tiering::TransitionOp::kDiscover) {
      const auto d0 = std::chrono::steady_clock::now();
      auto dres = execute_discover(&sal_ctx, req, static_cast<int>(worker_id));
      resp = std::move(dres.response);
      trace = dres.trace;
      discover_duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - d0)
                                 .count();
      record_outcome(metrics, tiering::TransitionOp::kDiscover, resp.outcome,
                     resp.snapshot ? resp.snapshot->size : 0, resp.duration_us);
      record_lookup(metrics, trace);
    } else {
      auto tres = execute_transition(&sal_ctx, req, static_cast<int>(worker_id), inflight, stop);
      resp = std::move(tres.response);
      decision = std::string(tres.decision);
      trace = tres.trace;
      phases = tres.phases;
      record_outcome(metrics, tiering::TransitionOp::kTransition, resp.outcome,
                     resp.snapshot ? resp.snapshot->size : 0, resp.duration_us);
      record_lookup(metrics, trace);
      record_transition_phases(metrics, phases);
    }
  } catch (const std::exception& e) {
    std::cerr << "rgw-tier-transitiond[w" << worker_id << "]: unhandled exception: " << e.what()
              << std::endl;
    resp.outcome = tiering::TransitionOutcome::kInternalError;
    resp.error_code = -EIO;
    resp.snapshot.reset();
    resp.job_id = req.job_id;
    resp.message = std::string("internal exception: ") + e.what();
    decision = "internal_exception";
    record_outcome(metrics, op, tiering::TransitionOutcome::kInternalError, 0, 0);
  } catch (...) {
    std::cerr << "rgw-tier-transitiond[w" << worker_id << "]: unhandled non-standard exception"
              << std::endl;
    resp.outcome = tiering::TransitionOutcome::kInternalError;
    resp.error_code = -EIO;
    resp.snapshot.reset();
    resp.job_id = req.job_id;
    resp.message = "unknown internal exception";
    decision = "internal_exception";
    record_outcome(metrics, op, tiering::TransitionOutcome::kInternalError, 0, 0);
  }

  // Response write deadline starts immediately before writing the response frame
  bool encode_failed = false;
  const bool written =
      send_encoded_response(fd, resp, cfg.response_write_timeout_ms, worker_id, &encode_failed);
  if (encode_failed || !written) {
    metrics.response_write_failures.fetch_add(1, std::memory_order_relaxed);
  }

  // Single-line JSON log for TRANSITION operation:
  // Log emission occurs AFTER response transmission so logging delays never delay client responses.
  if (op == tiering::TransitionOp::kTransition) {
    try {
      std::string log_line = format_transition_log_json(
          resp.job_id, resp.outcome, resp.error_code, resp.duration_us,
          resp.snapshot ? resp.snapshot->size : 0, req.target_storage_class,
          resp.snapshot ? resp.snapshot->storage_class : "", decision, trace, phases);
      (void)log_sink.try_emit(log_line);
    } catch (...) {
      log_sink.note_external_drop();
    }
  } else if (op == tiering::TransitionOp::kDiscover && cfg.log_discover) {
    try {
      std::string log_line = format_discover_log_json(resp.job_id, resp.outcome, resp.error_code,
                                                      discover_duration_us, trace);
      (void)log_sink.try_emit(log_line);
    } catch (...) {
      log_sink.note_external_drop();
    }
  }
}

}  // namespace

}  // namespace rgw::tier::transition

int main(int argc, char** argv) {
  using namespace rgw::tier::transition;

  std::string config_path;
  if (argc == 3 && std::string(argv[1]) == "--config") {
    config_path = argv[2];
  } else if (argc == 2 && std::string(argv[1]).rfind("--config=", 0) == 0) {
    config_path = std::string(argv[1]).substr(9);
  } else {
    std::cerr << "Usage: rgw-tier-transitiond --config <absolute-path-to-config.json>\n";
    return 2;
  }

  Config cfg;
  std::string err_msg;
  int r = load_config_from_file(config_path, &cfg, &err_msg);
  if (r != 0) {
    std::cerr << "rgw-tier-transitiond: failed to load config from " << config_path << ": "
              << err_msg << "\n";
    return 2;
  }

  // Mask shutdown signals before initializing Ceph or spawning any threads (including LogSink).
  // Ceph and LogSink create background threads; by setting the sigmask beforehand, all
  // subsequent threads inherit the mask, allowing the main thread to cleanly catch signals via
  // sigwait().
  sigset_t sigmask;
  r = block_shutdown_signals(&sigmask);
  if (r != 0) {
    std::cerr << "rgw-tier-transitiond: failed to block shutdown signals: " << strerror(-r) << "\n";
    return 1;
  }

  // Start best-effort asynchronous stdout logger immediately after signal mask setup
  LogSink log_sink(STDOUT_FILENO, LogSink::kDefaultCapacity);
  log_sink.start();

  auto stop_sink_and_exit = [&](int code) {
    if (!log_sink.stop(std::chrono::steady_clock::now() + kCleanLogFlush)) {
      std::_Exit(code);
    }
    return code;
  };

  // File lock to ensure single instance execution
  int lock_fd = open(cfg.lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (lock_fd < 0) {
    std::cerr << "rgw-tier-transitiond: failed to open lock file " << cfg.lock_path << ": "
              << strerror(errno) << "\n";
    return stop_sink_and_exit(1);
  }

  FileDescriptor instance_lock(lock_fd);
  if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK || errno == EAGAIN) {
      std::cerr
          << "rgw-tier-transitiond: another instance is already running (failed to acquire lock on "
          << cfg.lock_path << ")\n";
      return stop_sink_and_exit(1);
    }
    std::cerr << "rgw-tier-transitiond: flock error: " << strerror(errno) << "\n";
    return stop_sink_and_exit(1);
  }

  SalContext sal_ctx;
  r = init_sal(cfg, &sal_ctx, &err_msg);
  if (r != 0) {
    std::cerr << "rgw-tier-transitiond: SAL initialization failed: " << err_msg << "\n";
    return stop_sink_and_exit(1);
  }

  SocketIdentity socket_id;
  int listen_fd = prepare_listen_socket(cfg.socket_path, cfg.parsed_socket_mode(),
                                        std::min<int>(cfg.accept_queue_capacity, SOMAXCONN),
                                        &socket_id, &err_msg);
  if (listen_fd < 0) {
    std::cerr << "rgw-tier-transitiond: listen socket error: " << err_msg << "\n";
    shutdown_sal(&sal_ctx);
    return stop_sink_and_exit(1);
  }

  FileDescriptor listener(listen_fd);
  int wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake_fd < 0) {
    std::cerr << "rgw-tier-transitiond: failed to create eventfd: " << strerror(errno) << "\n";
    cleanup_listen_socket(cfg.socket_path, socket_id);
    shutdown_sal(&sal_ctx);
    return stop_sink_and_exit(1);
  }

  FileDescriptor wake(wake_fd);
  BoundedQueue<int> conn_queue(cfg.accept_queue_capacity);
  InflightSet inflight;
  Metrics metrics;

  std::atomic<size_t> workers_active{cfg.worker_threads};
  std::mutex workers_mu;
  std::condition_variable workers_cv;

  // Acceptor thread
  std::jthread acceptor([&, socket = std::move(listener)](std::stop_token stop) {
    std::stop_callback notify(stop, [wake_fd] {
      uint64_t value = 1;
      while (::write(wake_fd, &value, sizeof(value)) < 0 && errno == EINTR) {
      }
    });
    struct pollfd fds[2];
    fds[0].fd = socket.get();
    fds[0].events = POLLIN;
    fds[1].fd = wake_fd;
    fds[1].events = POLLIN;

    while (true) {
      int ret = poll(fds, 2, -1);
      if (ret < 0) {
        if (errno == EINTR) continue;
        std::cerr << "rgw-tier-transitiond: poll error: " << strerror(errno) << std::endl;
        continue;
      }
      if (fds[1].revents & POLLIN) {
        // Shutdown wake event
        break;
      }
      if (fds[0].revents & POLLIN) {
        int client_fd = accept4(socket.get(), nullptr, nullptr, SOCK_CLOEXEC);
        if (client_fd < 0) {
          if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN || errno == EWOULDBLOCK) {
            continue;
          }
          if (errno == EMFILE || errno == ENFILE) {
            metrics.overloaded.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
          }
          std::cerr << "rgw-tier-transitiond: accept error: " << strerror(errno) << std::endl;
          continue;
        }

        FileDescriptor client(client_fd);
        metrics.connections_accepted.fetch_add(1, std::memory_order_relaxed);
        metrics.queue_depth.store(conn_queue.size(), std::memory_order_relaxed);

        if (conn_queue.try_push(client_fd)) {
          client.release();
        } else {
          metrics.overloaded.fetch_add(1, std::memory_order_relaxed);
          tiering::TransitionResponse ovl;
          ovl.outcome = tiering::TransitionOutcome::kOverloaded;
          ovl.error_code = -EBUSY;
          ovl.job_id = "";
          ovl.message = "daemon accept queue full";
          if (auto frame = tiering::encode_transition_response(ovl)) {
            send(client_fd, frame->data(), frame->size(), MSG_DONTWAIT | MSG_NOSIGNAL);
          }
        }
      }
    }
  });

  // Worker threads
  const auto shutdown = acceptor.get_stop_token();
  std::vector<std::jthread> workers;
  workers.reserve(cfg.worker_threads);
  for (size_t i = 0; i < cfg.worker_threads; ++i) {
    workers.emplace_back([&, worker_id = i](std::stop_token stop) {
      std::stop_callback close_queue(stop, [&] { conn_queue.close(); });
      while (true) {
        auto opt_fd = conn_queue.pop();
        if (!opt_fd.has_value()) {
          break;  // Closed and drained
        }
        FileDescriptor client(*opt_fd);
        int client_fd = client.get();

        if (shutdown.stop_requested() || stop.stop_requested()) {
          reject_shutdown(client_fd, metrics);
          continue;
        }

        metrics.busy_workers.fetch_add(1, std::memory_order_relaxed);
        metrics.queue_depth.store(conn_queue.size(), std::memory_order_relaxed);

        handle_connection(client_fd, worker_id, sal_ctx, cfg, inflight, shutdown, metrics,
                          log_sink);

        metrics.busy_workers.fetch_sub(1, std::memory_order_relaxed);
      }

      if (--workers_active == 0) {
        std::lock_guard<std::mutex> lk(workers_mu);
        workers_cv.notify_all();
      }
    });
  }

  // Metrics reporter thread
  std::jthread metrics_reporter([&](std::stop_token stop) {
    StopSignal metrics_stop;
    std::stop_callback notify(stop, [&] { metrics_stop.request_stop(); });
    while (!metrics_stop.wait_for(std::chrono::milliseconds(cfg.metrics_interval_ms))) {
      metrics.inflight.store(inflight.size(), std::memory_order_relaxed);
      metrics.queue_depth.store(conn_queue.size(), std::memory_order_relaxed);
      metrics.log_records_dropped.store(log_sink.dropped(), std::memory_order_relaxed);
      metrics.log_write_errors.store(log_sink.write_errors(), std::memory_order_relaxed);

      try {
        std::string line = format_metrics_json(metrics, current_utc_timestamp());
        (void)log_sink.try_emit(line);
      } catch (...) {
        log_sink.note_external_drop();
      }
    }
  });

  metrics.ready.store(1, std::memory_order_relaxed);

  // Ready event to stdout
  try {
    (void)log_sink.try_emit(format_ready_event_json("1.0.0", cfg.worker_threads, cfg.socket_path,
                                                    sal_ctx.hooks.enabled()));
  } catch (...) {
    log_sink.note_external_drop();
  }

  while (true) {
    int sig = 0;
    int sig_err = sigwait(&sigmask, &sig);
    if (sig_err != 0) {
      if (sig_err == EINTR) continue;
      std::cerr << "rgw-tier-transitiond: sigwait error: " << strerror(sig_err) << std::endl;
      break;
    }
    if (sig == SIGHUP) {
      std::cerr << "rgw-tier-transitiond: SIGHUP ignored" << std::endl;
      continue;
    }
    if (sig == SIGTERM || sig == SIGINT) break;
  }

  const auto signal_time = std::chrono::steady_clock::now();

  // Keep the shutdown deadline independent of locks held by workers or Ceph.
  std::jthread watchdog([deadline = signal_time + std::chrono::milliseconds(cfg.shutdown_grace_ms) +
                                    kShutdownCleanupBudget](std::stop_token stop) {
    std::mutex mutex;
    std::unique_lock lock(mutex);
    std::condition_variable_any wake;
    wake.wait_until(lock, stop, deadline, [] { return false; });
    if (!stop.stop_requested()) std::_Exit(3);
  });

  acceptor.request_stop();
  acceptor.join();
  cleanup_listen_socket(cfg.socket_path, socket_id);
  for (auto& worker : workers) {
    worker.request_stop();
  }
  // Reply even when all workers are blocked in RGW until the grace deadline.
  for (int fd : conn_queue.drain()) {
    FileDescriptor client(fd);
    reject_shutdown(client.get(), metrics);
  }

  // try_emit shutdown_begin AFTER acceptor is stopped
  (void)log_sink.try_emit(R"({"event":"shutdown_begin"})");

  // Wait for active workers up to shutdown_grace_ms
  bool clean_exit = false;
  {
    std::unique_lock<std::mutex> lk(workers_mu);
    clean_exit = workers_cv.wait_for(lk, std::chrono::milliseconds(cfg.shutdown_grace_ms),
                                     [&]() { return workers_active.load() == 0; });
  }

  if (!clean_exit) {
    const size_t inflight_count = inflight.size();
    try {
      (void)log_sink.try_emit(format_shutdown_forced_json(inflight_count));
    } catch (...) {
      log_sink.note_external_drop();
    }
    (void)log_sink.stop(std::chrono::steady_clock::now() + kForcedLogFlush);
    // When grace expires with worker threads still executing inside Ceph SAL,
    // do NOT call DriverManager::close_storage(). Doing so would crash running
    // worker threads on invalid memory. We immediately terminate via _Exit(3).
    // _Exit bypasses static and local destructors, so it will never hang joining
    // a blocked writer thread.
    std::_Exit(3);
  }

  for (auto& w : workers) {
    if (w.joinable()) w.join();
  }

  // Stop metrics reporter and print final metrics
  metrics_reporter.request_stop();
  if (metrics_reporter.joinable()) {
    metrics_reporter.join();
  }
  metrics.ready.store(0, std::memory_order_relaxed);
  metrics.inflight.store(0, std::memory_order_relaxed);
  metrics.queue_depth.store(0, std::memory_order_relaxed);
  metrics.busy_workers.store(0, std::memory_order_relaxed);
  metrics.log_records_dropped.store(log_sink.dropped(), std::memory_order_relaxed);
  metrics.log_write_errors.store(log_sink.write_errors(), std::memory_order_relaxed);
  try {
    (void)log_sink.try_emit(format_metrics_json(metrics, current_utc_timestamp()));
  } catch (...) {
    log_sink.note_external_drop();
  }

  shutdown_sal(&sal_ctx);

  (void)log_sink.try_emit(R"({"event":"shutdown_clean"})");
  if (!log_sink.stop(std::chrono::steady_clock::now() + kCleanLogFlush)) {
    std::_Exit(0);
  }
  return 0;
}

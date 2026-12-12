/*
 * Copyright (c) 2025 - 2026 Munich Quantum Software Company GmbH
 * All rights reserved.
 *
 * Licensed under the Apache License v2.0 with LLVM Exceptions (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * https://llvm.org/LICENSE.txt
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
 * License for the specific language governing permissions and limitations under
 * the License.
 *
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
 */

#pragma once

#include "aws/braket/model/GetQuantumTaskResult.h"
#include "aws/braket/model/QuantumTaskStatus.h"
#include "aws/core/utils/json/JsonSerializer.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <string_view>
#include <thread>
#include <utility>

namespace braket_study_trace {

inline auto stream() noexcept -> std::FILE* {
  static auto* output = []() -> std::FILE* {
    const auto* path = std::getenv("QDMI_STUDY_TRACE");
    return path != nullptr && *path != '\0' ? std::fopen(path, "a") : nullptr;
  }();
  return output;
}

/// Hand buffered records to the operating system so that they survive a killed
/// process. Does nothing when tracing is off.
inline void flush() noexcept {
  if (auto* output = stream(); output != nullptr) {
    std::fflush(output);
  }
}

/// Postpones the flushes requested on this thread until the outermost scope
/// ends. Declared before the spans of a call, it writes after their records,
/// outside their timed regions.
class FlushScope {
public:
  explicit FlushScope(const bool flushAtEnd = false) noexcept {
    auto& current = state();
    ++current.depth;
    current.requested = current.requested || flushAtEnd;
  }
  FlushScope(const FlushScope&) = delete;
  auto operator=(const FlushScope&) -> FlushScope& = delete;
  ~FlushScope() {
    if (auto& current = state(); --current.depth == 0 && current.requested) {
      current.requested = false;
      flush();
    }
  }

  /// Flush now, or when the outermost scope on this thread ends.
  static void request() noexcept {
    if (auto& current = state(); current.depth == 0) {
      flush();
    } else {
      current.requested = true;
    }
  }

private:
  struct State {
    int depth = 0;
    bool requested = false;
  };
  static auto state() noexcept -> State& {
    thread_local State current;
    return current;
  }
};

inline auto now() noexcept -> long long {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline auto handle(const void* pointer) noexcept -> unsigned long long {
  return reinterpret_cast<std::uintptr_t>(pointer);
}

inline auto providerTiming(const char* remoteId,
                           const Aws::Braket::Model::GetQuantumTaskResult& task)
    -> Aws::Utils::Json::JsonValue {
  Aws::Utils::Json::JsonValue record;
  record.WithString("event", "provider_timing")
      .WithInt64("start_ns", now())
      .WithString("remote_id", remoteId)
      .WithString("status", Aws::Braket::Model::QuantumTaskStatusMapper::
                                GetNameForQuantumTaskStatus(task.GetStatus()));
  const auto& created = task.GetCreatedAt();
  const auto& ended = task.GetEndedAt();
  if (created.WasParseSuccessful() && created.Millis() > 0) {
    record.WithInt64("created_at_unix_ms", created.Millis());
  }
  if (ended.WasParseSuccessful() && ended.Millis() > 0) {
    record.WithInt64("ended_at_unix_ms", ended.Millis());
  }
  if (!task.GetRequestId().empty()) {
    record.WithString("request_id", task.GetRequestId());
  }
  return record;
}

struct Arguments {
  char json[256];

  Arguments(std::initializer_list<std::pair<const char*, unsigned long long>>
                fields) noexcept {
    json[0] = '\0';
    if (stream() == nullptr) {
      return;
    }
    std::size_t used = 0;
    for (const auto& [name, value] : fields) {
      const auto n =
          std::snprintf(json + used, sizeof(json) - used, "%s\"%s\":%llu",
                        used == 0 ? ",\"arguments\":{" : ",", name, value);
      if (n < 0 || static_cast<std::size_t>(n) >= sizeof(json) - used - 1) {
        json[0] = '\0';
        return;
      }
      used += static_cast<std::size_t>(n);
    }
    if (used != 0) {
      json[used++] = '}';
      json[used] = '\0';
    }
  }
};

class Span {
public:
  explicit Span(const char* event, const void* session = nullptr,
                const void* job = nullptr, std::ptrdiff_t programIndex = -1,
                const char* arguments = "") noexcept
      : output_(stream()), event_(event), session_(handle(session)),
        job_(handle(job)), programIndex_(programIndex), arguments_(arguments),
        start_(output_ != nullptr ? now() : 0) {}
  Span(const Span&) = delete;
  auto operator=(const Span&) -> Span& = delete;
  ~Span() { finish(); }

  void finish(long long value = 0) noexcept {
    if (output_ != nullptr) {
      const auto end = now();
      std::fprintf(output_,
                   "{\"event\":\"%s\",\"start_ns\":%lld,\"end_ns\":%lld,"
                   "\"thread\":%zu,\"session\":%llu,\"job\":%llu,"
                   "\"program_index\":%td,\"value\":%lld%s}\n",
                   event_, start_, end,
                   std::hash<std::thread::id>{}(std::this_thread::get_id()),
                   session_, job_, programIndex_, value, arguments_);
      output_ = nullptr;
    }
  }

private:
  std::FILE* output_;
  const char* event_;
  unsigned long long session_;
  unsigned long long job_;
  std::ptrdiff_t programIndex_;
  const char* arguments_;
  long long start_;
};

inline void accepted(const void* session, const void* job,
                     std::string_view remote_id) noexcept {
  if (auto* output = stream();
      output != nullptr && !remote_id.empty() &&
      remote_id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQR"
                                  "STUVWXYZ0123456789-_:./") ==
          std::string_view::npos) {
    std::fprintf(output,
                 "{\"event\":\"accepted\",\"start_ns\":%lld,\"session\":%llu,"
                 "\"job\":%llu,\"remote_id\":\"%.*s\"}\n",
                 now(), handle(session), handle(job),
                 static_cast<int>(remote_id.size()), remote_id.data());
  }
}

} // namespace braket_study_trace

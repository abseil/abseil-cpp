// Copyright 2023 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/status/internal/status_internal.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/macros.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/debugging/leak_check.h"
#include "absl/debugging/stacktrace.h"
#include "absl/debugging/symbolize.h"
#include "absl/functional/function_ref.h"
#include "absl/hash/hash.h"
#include "absl/status/status.h"
#include "absl/status/status_payload_printer.h"
#include "absl/strings/cord.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/optional_ref.h"
#include "absl/types/source_location.h"
#include "absl/types/span.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace status_internal {

void StatusRep::Unref() const {
  // Fast path: if ref==1, there is no need for a RefCountDec (since
  // this is the only reference and therefore no other thread is
  // allowed to be mucking with r).
  if (ref_.load(std::memory_order_acquire) == 1 ||
      ref_.fetch_sub(1, std::memory_order_acq_rel) - 1 == 0) {
    delete this;
  }
}

constexpr size_t kPayloadIndexThreshold = 8;

struct PayloadsIndex {
  struct Hash {
    using is_transparent = void;
    const absl::InlinedVector<Payload, 1>* payloads;

    size_t operator()(size_t index) const {
      return absl::HashOf(absl::string_view((*payloads)[index].type_url));
    }
    size_t operator()(absl::string_view type_url) const {
      return absl::HashOf(type_url);
    }
  };

  struct Eq {
    using is_transparent = void;
    const absl::InlinedVector<Payload, 1>* payloads;

    bool operator()(size_t a, size_t b) const {
      return a == b || (*payloads)[a].type_url == (*payloads)[b].type_url;
    }
    bool operator()(size_t a, absl::string_view b) const {
      return (*payloads)[a].type_url == b;
    }
    bool operator()(absl::string_view a, size_t b) const {
      return a == (*payloads)[b].type_url;
    }
  };

  explicit PayloadsIndex(const absl::InlinedVector<Payload, 1>* payloads)
      : by_url(0, Hash{payloads}, Eq{payloads}) {}

  absl::flat_hash_set<size_t, Hash, Eq> by_url;
};

void PayloadsIndexDeleter::operator()(
    PayloadsIndex* absl_nullable index) const {
  delete index;
}

Payloads::Payloads(const Payloads& other) : payloads_(other.payloads_) {
  if (ABSL_PREDICT_FALSE(other.index_ != nullptr)) {
    BuildIndex();
  }
}

void Payloads::BuildIndex() {
  index_.reset(new PayloadsIndex(&payloads_));
  index_->by_url.reserve(payloads_.size());
  for (size_t i = 0; i < payloads_.size(); ++i) {
    index_->by_url.insert(i);
  }
}

const Payload* absl_nullable Payloads::FindIndexed(
    absl::string_view type_url) const {
  auto it = index_->by_url.find(type_url);
  return it != index_->by_url.end() ? &payloads_[*it] : nullptr;
}

const Payload* absl_nullable Payloads::Find(absl::string_view type_url) const {
  if (ABSL_PREDICT_FALSE(index_ != nullptr)) {
    return FindIndexed(type_url);
  }
  for (const Payload& payload : payloads_) {
    if (payload.type_url == type_url) return &payload;
  }
  return nullptr;
}

void Payloads::SetIndexed(absl::string_view type_url, absl::Cord payload) {
  bool inserted = false;
  auto it = index_->by_url.lazy_emplace(type_url, [&](const auto& ctor) {
    inserted = true;
    const size_t new_index = payloads_.size();
    payloads_.push_back({std::string(type_url), std::move(payload)});
    ctor(new_index);
  });
  if (!inserted) {
    payloads_[*it].payload = std::move(payload);
  }
}

void Payloads::Set(absl::string_view type_url, absl::Cord payload) {
  if (ABSL_PREDICT_FALSE(index_ != nullptr)) {
    SetIndexed(type_url, std::move(payload));
    return;
  }
  for (Payload& existing : payloads_) {
    if (existing.type_url == type_url) {
      existing.payload = std::move(payload);
      return;
    }
  }
  payloads_.push_back({std::string(type_url), std::move(payload)});
  if (ABSL_PREDICT_FALSE(payloads_.size() > kPayloadIndexThreshold)) {
    BuildIndex();
  }
}

bool Payloads::EraseIndexed(absl::string_view type_url) {
  auto it = index_->by_url.find(type_url);
  if (it == index_->by_url.end()) return false;
  const size_t idx = *it;
  index_->by_url.erase(it);
  const size_t last = payloads_.size() - 1;
  if (idx != last) {
    index_->by_url.erase(last);
    payloads_[idx] = std::move(payloads_[last]);
    index_->by_url.insert(idx);
  }
  payloads_.pop_back();
  if (payloads_.empty()) {
    index_.reset();
  }
  return true;
}

bool Payloads::Erase(absl::string_view type_url) {
  if (ABSL_PREDICT_FALSE(index_ != nullptr)) {
    return EraseIndexed(type_url);
  }
  for (size_t i = 0; i < payloads_.size(); ++i) {
    if (payloads_[i].type_url == type_url) {
      if (i + 1 != payloads_.size()) {
        payloads_[i] = std::move(payloads_.back());
      }
      payloads_.pop_back();
      return true;
    }
  }
  return false;
}

std::optional<absl::Cord> StatusRep::GetPayload(
    absl::string_view type_url) const {
  if (payloads_ == nullptr) return std::nullopt;
  if (const Payload* payload = payloads_->Find(type_url)) {
    return payload->payload;
  }
  return std::nullopt;
}

void StatusRep::SetPayload(absl::string_view type_url, absl::Cord payload) {
  if (payloads_ == nullptr) {
    payloads_ = std::make_unique<status_internal::Payloads>(type_url,
                                                            std::move(payload));
    return;
  }
  payloads_->Set(type_url, std::move(payload));
}

StatusRep::EraseResult StatusRep::ErasePayload(absl::string_view type_url) {
  if (payloads_ == nullptr || !payloads_->Erase(type_url)) {
    return {false, Status::PointerToRep(this)};
  }
  if (payloads_->empty() && message_.empty() &&
      code_ != absl::StatusCode::kOk) {
    // Special case: If this can be represented inlined, it MUST be inlined
    // (== depends on this behavior). An out-of-line StatusRep with
    // StatusCode::kOk originates from Status::MakeNonOkStatusWithOkCode and
    // must stay out-of-line so it does not become OkStatus().
    EraseResult result = {true, Status::CodeToInlinedRep(code_)};
    Unref();
    return result;
  }
  return {true, Status::PointerToRep(this)};
}

void StatusRep::ForEachPayload(
    absl::FunctionRef<void(absl::string_view, const absl::Cord&)> visitor)
    const {
  if (auto* payloads = payloads_.get()) {
    absl::Span<const Payload> span = payloads->span();
    bool in_reverse =
        span.size() > 1 && reinterpret_cast<uintptr_t>(payloads) % 13 > 6;

    for (size_t index = 0; index < span.size(); ++index) {
      const auto& elem = span[in_reverse ? span.size() - 1 - index : index];

#ifdef NDEBUG
      visitor(elem.type_url, elem.payload);
#else
      // In debug mode invalidate the type url to prevent users from relying on
      // this string lifetime.

      // NOLINTNEXTLINE intentional extra conversion to force temporary.
      visitor(std::string(elem.type_url), elem.payload);
#endif  // NDEBUG
    }
  }
}

absl::Span<const SourceLocation> StatusRep::GetSourceLocations() const {
  return absl::MakeSpan(source_locations_);
}

void StatusRep::AddSourceLocation(absl::SourceLocation loc) {
  source_locations_.push_back(loc);
}

std::string StatusRep::ToString(StatusToStringMode mode) const {
  std::string text;
  absl::StrAppend(&text, absl::StatusCodeToString(code()), ": ", message());

  const bool with_payload = (mode & StatusToStringMode::kWithPayload) ==
                            StatusToStringMode::kWithPayload;

  if (with_payload) {
    status_internal::StatusPayloadPrinter printer =
        status_internal::GetStatusPayloadPrinter();
    this->ForEachPayload([&](absl::string_view type_url,
                             const absl::Cord& payload) {
      std::optional<std::string> result;
      if (printer) result = printer(type_url, payload);
      absl::StrAppend(
          &text, " [", type_url, "='",
          result.has_value() ? *result : absl::CHexEscape(std::string(payload)),
          "']");
    });
  }
  const bool with_source_location =
      (mode & StatusToStringMode::kWithSourceLocation) ==
      StatusToStringMode::kWithSourceLocation;
  if (with_source_location && !source_locations_.empty()) {
    absl::string_view whitespace = (absl::Hash<int>{}(42) % 2 == 0) ? "" : " ";
    absl::StrAppend(&text, "\n=== Source Location Trace: ===", whitespace,
                    "\n");
    for (const absl::SourceLocation loc : GetSourceLocations()) {
      absl::StrAppend(&text, loc.file_name(), ":", loc.line(), "\n");
    }
  }

  return text;
}

static bool PayloadsEqual(const Payloads& lhs, const Payloads& rhs) {
  const Payloads* larger = &lhs;
  const Payloads* smaller = &rhs;
  if (larger->size() < smaller->size()) {
    std::swap(larger, smaller);
  }
  if ((larger->size() - smaller->size()) > 1) return false;
  for (const auto& payload : larger->span()) {

    const Payload* other_payload = smaller->Find(payload.type_url);
    if (other_payload == nullptr) return false;
    if (payload.payload != other_payload->payload) {
      return false;
    }
  }
  return true;
}

bool StatusRep::operator==(const StatusRep& other) const {
  assert(this != &other);
  if (code_ != other.code_) return false;
  if (message_ != other.message_) return false;
  const status_internal::Payloads* this_payloads = payloads_.get();
  const status_internal::Payloads* other_payloads = other.payloads_.get();
  if (this_payloads == nullptr && other_payloads == nullptr) return true;
  if (this_payloads != nullptr && other_payloads != nullptr) {
    return PayloadsEqual(*this_payloads, *other_payloads);
  }

  const status_internal::Payloads no_payloads;
  return PayloadsEqual(this_payloads ? *this_payloads : no_payloads,
                       other_payloads ? *other_payloads : no_payloads);
}

StatusRep* absl_nonnull StatusRep::Clone(
    absl::optional_ref<absl::string_view> new_message, bool include_payloads,
    bool include_source_locations) const {
  // Optimization: no need to create a clone if we already have a refcount of 1.
  if (ref_.load(std::memory_order_acquire) == 1 && !new_message.has_value() &&
      include_payloads && include_source_locations) {
    // All StatusRep instances are heap allocated and mutable, therefore this
    // const_cast will never cast away const from a stack instance.
    //
    // CloneAndUnref is the only method that doesn't involve an external cast to
    // get a mutable StatusRep* from the uintptr_t rep stored in Status.
    return const_cast<StatusRep*>(this);
  }
  std::unique_ptr<status_internal::Payloads> payloads;
  if (include_payloads && payloads_) {
    payloads = std::make_unique<status_internal::Payloads>(*payloads_);
  }
  auto* new_rep =
      new StatusRep(code_, new_message.value_or(message_), std::move(payloads));
  if (include_source_locations) {
    new_rep->source_locations_ = source_locations_;
  }
  return new_rep;
}

StatusRep* absl_nonnull StatusRep::CloneAndUnref() const {
  return CloneAndUnref(std::nullopt, true, true);
}

StatusRep* absl_nonnull StatusRep::CloneAndUnref(
    absl::optional_ref<absl::string_view> new_message, bool include_payloads,
    bool include_source_locations) const {
  StatusRep* new_rep =
      Clone(new_message, /*include_payloads=*/include_payloads,
            /*include_source_locations=*/include_source_locations);
  if (new_rep != this) {
    Unref();
  }
  return new_rep;
}

// Convert canonical code to a value known to this binary.
absl::StatusCode MapToLocalCode(int value) {
  absl::StatusCode code = static_cast<absl::StatusCode>(value);
  switch (code) {
    case absl::StatusCode::kOk:
    case absl::StatusCode::kCancelled:
    case absl::StatusCode::kUnknown:
    case absl::StatusCode::kInvalidArgument:
    case absl::StatusCode::kDeadlineExceeded:
    case absl::StatusCode::kNotFound:
    case absl::StatusCode::kAlreadyExists:
    case absl::StatusCode::kPermissionDenied:
    case absl::StatusCode::kResourceExhausted:
    case absl::StatusCode::kFailedPrecondition:
    case absl::StatusCode::kAborted:
    case absl::StatusCode::kOutOfRange:
    case absl::StatusCode::kUnimplemented:
    case absl::StatusCode::kInternal:
    case absl::StatusCode::kUnavailable:
    case absl::StatusCode::kDataLoss:
    case absl::StatusCode::kUnauthenticated:
      return code;
    default:
      return absl::StatusCode::kUnknown;
  }
}

const char* absl_nonnull MakeCheckFailString(
    const absl::Status* absl_nonnull status, const char* absl_nonnull prefix) {
  // There's no need to free this string since the process is crashing.
  return absl::IgnoreLeak(
             new std::string(absl::StrCat(
                 prefix, " (",
                 status->ToString(StatusToStringMode::kWithEverything), ")")))
      ->c_str();
}

}  // namespace status_internal

ABSL_NAMESPACE_END
}  // namespace absl

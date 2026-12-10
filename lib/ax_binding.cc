#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <napi.h>
#include <utility>

#include "ax_common.h"

namespace ax {
namespace {

Napi::Value toJs(Napi::Env env, const ElementInfo& e, bool withDepth = false) {
  auto o = Napi::Object::New(env);
  o.Set("role", e.role);
  if (e.subrole) o.Set("subrole", *e.subrole);
  if (e.id) o.Set("id", *e.id);
  if (e.label) o.Set("label", *e.label);
  o.Set("enabled", e.enabled);
  o.Set("focused", e.focused);
  if (e.valueLength) o.Set("valueLength", *e.valueLength);
  if (withDepth) o.Set("depth", e.depth);
  return o;
}

Napi::Value toJs(Napi::Env env, const Observation& ob) {
  auto o = Napi::Object::New(env);
  o.Set("frontmost", ob.frontmost);
  o.Set("windowVisible", ob.windowVisible);

  auto dialog = Napi::Object::New(env);
  switch (ob.dialog.kind) {
    case DialogKind::None:
      dialog.Set("kind", "none");
      break;
    case DialogKind::Leave: {
      dialog.Set("kind", "leave");
      auto buttons = Napi::Array::New(env);
      uint32_t i = 0;
      if (ob.dialog.hasLeave) buttons.Set(i++, "leave");
      if (ob.dialog.hasStay) buttons.Set(i++, "stay");
      dialog.Set("buttons", buttons);
      break;
    }
    case DialogKind::Other:
      dialog.Set("kind", "other");
      dialog.Set("buttonCount", ob.dialog.buttonCount);
      break;
  }
  o.Set("dialog", dialog);

  o.Set("addressBarUrl", ob.addressBarUrl ? Napi::Value(Napi::String::New(env, *ob.addressBarUrl)) : env.Null());

  if (ob.page) {
    auto p = Napi::Object::New(env);
    p.Set("url", ob.page->url);
    p.Set("title", ob.page->title);
    p.Set("loaded", ob.page->loaded);
    p.Set("busy", ob.page->busy);
    p.Set("generation", ob.page->generation);
    o.Set("page", p);
  } else {
    o.Set("page", env.Null());
  }

  o.Set("focused", ob.focused ? toJs(env, *ob.focused) : env.Null());
  o.Set("truncated", ob.truncated);
  return o;
}

// One native call per pid runs at a time, so a hung browser ties up one libuv thread
// instead of the whole pool. Later calls wait their turn, up to kMaxWaitingPerPid.
// Keyed by env too, so a job is only ever queued from its own JS thread.
constexpr size_t kMaxWaitingPerPid = 8;
using LaneKey = std::pair<napi_env, int>;

struct Lane {
  bool running = false;
  std::deque<Napi::AsyncWorker*> waiting;
};

std::mutex lanesMu;
std::map<LaneKey, Lane>& lanes() {
  static auto* m = new std::map<LaneKey, Lane>();
  return *m;
}

// Runs the job now, parks it, or returns false when the lane is full
bool admit(const LaneKey& key, Napi::AsyncWorker* job) {
  std::lock_guard<std::mutex> lock(lanesMu);
  Lane& lane = lanes()[key];
  if (!lane.running) {
    lane.running = true;
    job->Queue();
    return true;
  }
  if (lane.waiting.size() >= kMaxWaitingPerPid) return false;
  lane.waiting.push_back(job);
  return true;
}

void release(const LaneKey& key) {
  std::lock_guard<std::mutex> lock(lanesMu);
  auto it = lanes().find(key);
  if (it == lanes().end()) return;
  if (it->second.waiting.empty()) {
    lanes().erase(it);
    return;
  }
  Napi::AsyncWorker* next = it->second.waiting.front();
  it->second.waiting.pop_front();
  next->Queue();
}

// Runs a native job off the JS thread and settles a promise. Rejections carry
// only a stable code, as both Error.message and Error.code.
template <typename R>
class Job : public Napi::AsyncWorker {
 public:
  using Run = std::function<Err(R&)>;
  using Convert = std::function<Napi::Value(Napi::Env, const R&)>;

  // pid 0 means the call touches no app and skips the per-pid lane
  Job(Napi::Env env, int pid, Run run, Convert convert)
      : Napi::AsyncWorker(Napi::Function::New(env, [](const Napi::CallbackInfo&) {})),
        deferred_(Napi::Promise::Deferred::New(env)),
        lane_(static_cast<napi_env>(env), pid),
        run_(std::move(run)),
        convert_(std::move(convert)) {}

  Napi::Promise Promise() { return deferred_.Promise(); }

 protected:
  void Execute() override {
    Err e = run_(result_);
    if (e != Err::None) SetError(errCode(e));
  }

  void OnOK() override {
    deferred_.Resolve(convert_(Env(), result_));
    if (lane_.second > 0) release(lane_);
  }

  void OnError(const Napi::Error& error) override {
    auto err = Napi::Error::New(Env(), error.Message());
    err.Value().Set("code", error.Message());
    deferred_.Reject(err.Value());
    if (lane_.second > 0) release(lane_);
  }

 private:
  Napi::Promise::Deferred deferred_;
  LaneKey lane_;
  Run run_;
  Convert convert_;
  R result_{};
};

Napi::Value reject(Napi::Env env, Err e) {
  auto d = Napi::Promise::Deferred::New(env);
  auto err = Napi::Error::New(env, errCode(e));
  err.Value().Set("code", errCode(e));
  d.Reject(err.Value());
  return d.Promise();
}

template <typename R>
Napi::Value start(Napi::Env env, int pid, typename Job<R>::Run run, typename Job<R>::Convert convert) {
  auto* job = new Job<R>(env, pid, std::move(run), std::move(convert));
  auto promise = job->Promise();
  if (pid <= 0) {
    job->Queue();
    return promise;
  }
  if (!admit(LaneKey(static_cast<napi_env>(env), pid), job)) {
    // Never queued, so the worker is not self-deleting yet
    delete job;
    return reject(env, Err::Busy);
  }
  return promise;
}

// Int32Value would silently wrap or truncate, so the double is checked first
bool readPid(const Napi::CallbackInfo& info, int& pid) {
  if (info.Length() < 1 || !info[0].IsNumber()) return false;
  double d = info[0].As<Napi::Number>().DoubleValue();
  if (!std::isfinite(d) || d != std::floor(d) || d < 1 || d > INT32_MAX) return false;
  pid = static_cast<int>(d);
  return true;
}

// Far above the node budget, so no real page has that many matches before one anchor
constexpr double kMaxNth = 1000000;

// An empty or blank prefix would match every element
bool isBlank(const std::string& s) { return s.find_first_not_of(" \t\r\n") == std::string::npos; }

bool has(const Napi::Object& o, const char* key) { return !o.Get(key).IsUndefined(); }

// Reads label or labelPrefix (never both) into q.label; found is false when neither is present.
// Labels are compared trimmed, so a blank one could only match unlabelled noise.
bool readLabel(const Napi::Object& o, Query& q, bool& found) {
  auto label = o.Get("label");
  auto prefix = o.Get("labelPrefix");
  found = false;
  if (!label.IsUndefined() && !prefix.IsUndefined()) return false;
  if (!label.IsUndefined()) {
    if (!label.IsString()) return false;
    q.label = label.As<Napi::String>().Utf8Value();
    if (isBlank(q.label)) return false;
    found = true;
  } else if (!prefix.IsUndefined()) {
    if (!prefix.IsString()) return false;
    q.label = prefix.As<Napi::String>().Utf8Value();
    if (isBlank(q.label)) return false;
    q.labelPrefix = true;
    found = true;
  }
  return true;
}

bool readAnchored(const Napi::Object& o, Query& q) {
  auto str = [&](const Napi::Value& x, std::string& out) {
    if (!x.IsString()) return false;
    out = x.As<Napi::String>().Utf8Value();
    return true;
  };
  // A mixed query would silently ignore half of it
  if (!o.Get("id").IsUndefined() || !o.Get("idPrefix").IsUndefined()) return false;
  q.kind = Query::Kind::Anchored;
  if (!str(o.Get("role"), q.role) || q.role.empty()) return false;
  if (!readLabel(o, q, q.hasLabel)) return false;
  auto before = o.Get("before");
  if (!before.IsObject() || !str(before.As<Napi::Object>().Get("id"), q.anchorId) || q.anchorId.empty()) return false;
  auto nth = o.Get("nth");
  if (!nth.IsNumber()) return false;
  double n = nth.As<Napi::Number>().DoubleValue();
  if (n != std::floor(n) || n < 1 || n > kMaxNth) return false;
  q.nth = static_cast<int>(n);
  return true;
}

// Every key must belong to one query shape; a mixed query would silently ignore half of it
bool readQuery(const Napi::Value& v, Query& q) {
  if (!v.IsObject()) return false;
  auto o = v.As<Napi::Object>();
  if (has(o, "before")) return readAnchored(o, q);
  if (has(o, "nth")) return false;
  auto str = [&](const char* k, std::string& out) {
    auto x = o.Get(k);
    if (!x.IsString()) return false;
    out = x.As<Napi::String>().Utf8Value();
    return !out.empty();
  };
  bool byId = has(o, "id");
  bool byPrefix = has(o, "idPrefix");
  bool byRole = has(o, "role") || has(o, "label") || has(o, "labelPrefix");
  if (byId + byPrefix + byRole != 1) return false;
  if (byId) {
    q.kind = Query::Kind::Id;
    return str("id", q.id);
  }
  if (byPrefix) {
    q.kind = Query::Kind::IdPrefix;
    return str("idPrefix", q.id);
  }
  bool hasLabel = false;
  q.kind = Query::Kind::RoleLabel;
  return str("role", q.role) && readLabel(o, q, hasLabel) && hasLabel;
}

Napi::Value axObserve(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::InvalidArgument);
  return start<Observation>(
      env, pid, [pid](Observation& r) { return native::observe(pid, r); },
      [](Napi::Env e, const Observation& r) { return toJs(e, r); });
}

Napi::Value axFind(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  Query q;
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::InvalidArgument);
  return start<std::vector<ElementInfo>>(
      env, pid, [pid, q](std::vector<ElementInfo>& r) { return native::find(pid, q, r); },
      [](Napi::Env e, const std::vector<ElementInfo>& r) -> Napi::Value {
        auto arr = Napi::Array::New(e, r.size());
        for (size_t i = 0; i < r.size(); i++) arr.Set(static_cast<uint32_t>(i), toJs(e, r[i]));
        return arr;
      });
}

Napi::Value axFocus(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  Query q;
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::InvalidArgument);
  return start<bool>(
      env, pid, [pid, q](bool& r) { return native::focus(pid, q, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

Napi::Value axFocusDocument(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::InvalidArgument);
  return start<bool>(
      env, pid, [pid](bool& r) { return native::focusDocument(pid, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

Napi::Value axReadValue(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  Query q;
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::InvalidArgument);
  return start<std::optional<std::string>>(
      env, pid, [pid, q](std::optional<std::string>& r) { return native::readValue(pid, q, r); },
      [](Napi::Env e, const std::optional<std::string>& r) -> Napi::Value {
        return r ? Napi::Value(Napi::String::New(e, *r)) : e.Null();
      });
}

Napi::Value axPressDialogButton(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid) || info.Length() < 2 || !info[1].IsString()) return reject(env, Err::InvalidArgument);
  auto which = info[1].As<Napi::String>().Utf8Value();
  if (which != "leave" && which != "stay") return reject(env, Err::InvalidArgument);
  DialogButton b = which == "leave" ? DialogButton::Leave : DialogButton::Stay;
  return start<bool>(
      env, pid, [pid, b](bool& r) { return native::pressDialogButton(pid, b, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

Napi::Value axInventory(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::InvalidArgument);
  return start<std::vector<ElementInfo>>(
      env, pid, [pid](std::vector<ElementInfo>& r) { return native::inventory(pid, r); },
      [](Napi::Env e, const std::vector<ElementInfo>& r) -> Napi::Value {
        auto arr = Napi::Array::New(e, r.size());
        for (size_t i = 0; i < r.size(); i++) arr.Set(static_cast<uint32_t>(i), toJs(e, r[i], true));
        return arr;
      });
}

Napi::Value axSetManualAccessibility(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::InvalidArgument);
  return start<int>(
      env, pid, [pid](int& r) { return native::setManualAccessibility(pid, r); },
      [](Napi::Env e, const int& r) -> Napi::Value {
        auto o = Napi::Object::New(e);
        o.Set("ok", r == 0);
        o.Set("axError", r);
        return o;
      });
}

Napi::Value axIsTrusted(const Napi::CallbackInfo& info) {
  return start<bool>(
      info.Env(), 0,
      [](bool& r) {
        r = native::isTrusted();
        return Err::None;
      },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

}  // namespace

void Register(Napi::Env env, Napi::Object exports) {
  exports.Set("axObserve", Napi::Function::New(env, axObserve));
  exports.Set("axFind", Napi::Function::New(env, axFind));
  exports.Set("axFocus", Napi::Function::New(env, axFocus));
  exports.Set("axFocusDocument", Napi::Function::New(env, axFocusDocument));
  exports.Set("axReadValue", Napi::Function::New(env, axReadValue));
  exports.Set("axPressDialogButton", Napi::Function::New(env, axPressDialogButton));
  exports.Set("axInventory", Napi::Function::New(env, axInventory));
  exports.Set("axSetManualAccessibility", Napi::Function::New(env, axSetManualAccessibility));
  exports.Set("axIsTrusted", Napi::Function::New(env, axIsTrusted));
}

}  // namespace ax

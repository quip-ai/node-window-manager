#include <cmath>
#include <functional>
#include <memory>
#include <napi.h>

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
  return o;
}

// Runs a native job off the JS thread and settles a promise. Rejections carry
// only a stable code, as both Error.message and Error.code.
template <typename R>
class Job : public Napi::AsyncWorker {
 public:
  using Run = std::function<Err(R&)>;
  using Convert = std::function<Napi::Value(Napi::Env, const R&)>;

  Job(Napi::Env env, Run run, Convert convert)
      : Napi::AsyncWorker(Napi::Function::New(env, [](const Napi::CallbackInfo&) {})),
        deferred_(Napi::Promise::Deferred::New(env)),
        run_(std::move(run)),
        convert_(std::move(convert)) {}

  Napi::Promise Promise() { return deferred_.Promise(); }

 protected:
  void Execute() override {
    Err e = run_(result_);
    if (e != Err::None) SetError(errCode(e));
  }

  void OnOK() override { deferred_.Resolve(convert_(Env(), result_)); }

  void OnError(const Napi::Error& error) override {
    auto err = Napi::Error::New(Env(), error.Message());
    err.Value().Set("code", error.Message());
    deferred_.Reject(err.Value());
  }

 private:
  Napi::Promise::Deferred deferred_;
  Run run_;
  Convert convert_;
  R result_{};
};

template <typename R>
Napi::Value start(Napi::Env env, typename Job<R>::Run run, typename Job<R>::Convert convert) {
  auto* job = new Job<R>(env, std::move(run), std::move(convert));
  auto promise = job->Promise();
  job->Queue();
  return promise;
}

Napi::Value reject(Napi::Env env, Err e) {
  auto d = Napi::Promise::Deferred::New(env);
  auto err = Napi::Error::New(env, errCode(e));
  err.Value().Set("code", errCode(e));
  d.Reject(err.Value());
  return d.Promise();
}

bool readPid(const Napi::CallbackInfo& info, int& pid) {
  if (info.Length() < 1 || !info[0].IsNumber()) return false;
  pid = info[0].As<Napi::Number>().Int32Value();
  return pid > 0;
}

// Far above the node budget, so no real page has that many matches before one anchor
constexpr double kMaxNth = 1000000;

// An empty or blank prefix would match every element
bool isBlank(const std::string& s) { return s.find_first_not_of(" \t\r\n") == std::string::npos; }

// Reads label or labelPrefix (never both) into q.label; found is false when neither is present
bool readLabel(const Napi::Object& o, Query& q, bool& found) {
  auto label = o.Get("label");
  auto prefix = o.Get("labelPrefix");
  found = false;
  if (!label.IsUndefined() && !prefix.IsUndefined()) return false;
  if (!label.IsUndefined()) {
    if (!label.IsString()) return false;
    q.label = label.As<Napi::String>().Utf8Value();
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

bool readQuery(const Napi::Value& v, Query& q) {
  if (!v.IsObject()) return false;
  auto o = v.As<Napi::Object>();
  if (!o.Get("before").IsUndefined()) return readAnchored(o, q);
  auto str = [&](const char* k, std::string& out) {
    auto x = o.Get(k);
    if (!x.IsString()) return false;
    out = x.As<Napi::String>().Utf8Value();
    return true;
  };
  if (str("id", q.id)) {
    q.kind = Query::Kind::Id;
    return !q.id.empty();
  }
  if (str("idPrefix", q.id)) {
    q.kind = Query::Kind::IdPrefix;
    return !q.id.empty();
  }
  bool hasLabel = false;
  if (str("role", q.role) && readLabel(o, q, hasLabel) && hasLabel) {
    q.kind = Query::Kind::RoleLabel;
    return !q.role.empty();
  }
  return false;
}

Napi::Value axObserve(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::Failed);
  return start<Observation>(
      env, [pid](Observation& r) { return native::observe(pid, r); },
      [](Napi::Env e, const Observation& r) { return toJs(e, r); });
}

Napi::Value axFind(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  Query q;
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::Failed);
  return start<std::vector<ElementInfo>>(
      env, [pid, q](std::vector<ElementInfo>& r) { return native::find(pid, q, r); },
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
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::Failed);
  return start<bool>(
      env, [pid, q](bool& r) { return native::focus(pid, q, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

Napi::Value axFocusDocument(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::Failed);
  return start<bool>(
      env, [pid](bool& r) { return native::focusDocument(pid, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

Napi::Value axReadValue(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  Query q;
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::Failed);
  return start<std::optional<std::string>>(
      env, [pid, q](std::optional<std::string>& r) { return native::readValue(pid, q, r); },
      [](Napi::Env e, const std::optional<std::string>& r) -> Napi::Value {
        return r ? Napi::Value(Napi::String::New(e, *r)) : e.Null();
      });
}

Napi::Value axPressDialogButton(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid) || info.Length() < 2 || !info[1].IsString()) return reject(env, Err::Failed);
  auto which = info[1].As<Napi::String>().Utf8Value();
  if (which != "leave" && which != "stay") return reject(env, Err::Failed);
  DialogButton b = which == "leave" ? DialogButton::Leave : DialogButton::Stay;
  return start<bool>(
      env, [pid, b](bool& r) { return native::pressDialogButton(pid, b, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

// Only a role+label query for a menu item: an id or anchored query could reach any control
Napi::Value axPressOption(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  Query q;
  if (!readPid(info, pid) || info.Length() < 2 || !readQuery(info[1], q)) return reject(env, Err::Failed);
  if (q.kind != Query::Kind::RoleLabel || q.role != "AXMenuItem" || isBlank(q.label)) return reject(env, Err::Failed);
  return start<bool>(
      env, [pid, q](bool& r) { return native::pressOption(pid, q, r); },
      [](Napi::Env e, const bool& r) -> Napi::Value { return Napi::Boolean::New(e, r); });
}

Napi::Value axInventory(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::Failed);
  return start<std::vector<ElementInfo>>(
      env, [pid](std::vector<ElementInfo>& r) { return native::inventory(pid, r); },
      [](Napi::Env e, const std::vector<ElementInfo>& r) -> Napi::Value {
        auto arr = Napi::Array::New(e, r.size());
        for (size_t i = 0; i < r.size(); i++) arr.Set(static_cast<uint32_t>(i), toJs(e, r[i], true));
        return arr;
      });
}

Napi::Value axSetManualAccessibility(const Napi::CallbackInfo& info) {
  auto env = info.Env();
  int pid;
  if (!readPid(info, pid)) return reject(env, Err::Failed);
  return start<int>(
      env, [pid](int& r) { return native::setManualAccessibility(pid, r); },
      [](Napi::Env e, const int& r) -> Napi::Value {
        auto o = Napi::Object::New(e);
        o.Set("ok", r == 0);
        o.Set("axError", r);
        return o;
      });
}

Napi::Value axIsTrusted(const Napi::CallbackInfo& info) {
  return start<bool>(
      info.Env(),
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
  exports.Set("axPressOption", Napi::Function::New(env, axPressOption));
  exports.Set("axInventory", Napi::Function::New(env, axInventory));
  exports.Set("axSetManualAccessibility", Napi::Function::New(env, axSetManualAccessibility));
  exports.Set("axIsTrusted", Napi::Function::New(env, axIsTrusted));
}

}  // namespace ax

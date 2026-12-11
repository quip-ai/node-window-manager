// Accessibility sensor for browsers on macOS. Reads only the focused window and
// any dialog windows. Page content is entered only for find/inventory, and only
// controls are reported.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

#include <signal.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "ax_common.h"

namespace ax {
namespace native {
namespace {

constexpr int kMaxDepth = 64;
constexpr int kMaxNodes = 20000;
// A dialog window is tiny; a bigger tree means it is really a browser window
constexpr int kDialogDepth = 8;
constexpr int kDialogNodes = 120;
// Per AX message; AX only applies it to the element it is set on, so copyAttr sets it on
// every element it hands out
constexpr float kMessagingTimeoutSec = 1.0f;
// Whole call, so a slow-but-answering browser can't stretch a walk out over minutes
constexpr auto kCallDeadline = std::chrono::milliseconds(5000);
// Inventory is a diagnostic over the whole page and returns what it has when time runs out
constexpr auto kInventoryDeadline = std::chrono::milliseconds(15000);
constexpr size_t kLabelMax = 80;
constexpr size_t kInventoryLabelMax = 40;

// Owns one +1 CoreFoundation reference
class Ref {
 public:
  Ref() = default;
  explicit Ref(CFTypeRef p) : p_(p) {}
  Ref(Ref&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  Ref& operator=(Ref&& o) noexcept {
    if (this != &o) {
      reset();
      p_ = o.p_;
      o.p_ = nullptr;
    }
    return *this;
  }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  ~Ref() { reset(); }

  static Ref retain(CFTypeRef p) {
    if (p) CFRetain(p);
    return Ref(p);
  }
  void reset() {
    if (p_) CFRelease(p_);
    p_ = nullptr;
  }
  CFTypeRef get() const { return p_; }
  AXUIElementRef el() const { return static_cast<AXUIElementRef>(const_cast<void*>(p_)); }
  explicit operator bool() const { return p_ != nullptr; }

 private:
  CFTypeRef p_ = nullptr;
};

struct Ctx {
  bool timedOut = false;
  bool apiDisabled = false;
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + kCallDeadline;
};

// Once timed out, every later AX call is skipped so the call unwinds without more IPC
bool expired(Ctx& ctx) {
  if (!ctx.timedOut && std::chrono::steady_clock::now() > ctx.deadline) ctx.timedOut = true;
  return ctx.timedOut;
}

struct Budget {
  int nodes;
  int depth;
  bool truncated = false;
};

void bound(CFTypeRef v) {
  if (CFGetTypeID(v) == AXUIElementGetTypeID()) {
    AXUIElementSetMessagingTimeout(static_cast<AXUIElementRef>(const_cast<void*>(v)), kMessagingTimeoutSec);
  }
}

Ref copyAttr(Ctx& ctx, AXUIElementRef el, CFStringRef name) {
  if (expired(ctx)) return Ref();
  CFTypeRef v = nullptr;
  AXError e = AXUIElementCopyAttributeValue(el, name, &v);
  if (e == kAXErrorCannotComplete) ctx.timedOut = true;
  if (e == kAXErrorAPIDisabled) ctx.apiDisabled = true;
  if (e != kAXErrorSuccess || !v) return Ref();
  Ref out(v);
  if (CFGetTypeID(v) == CFArrayGetTypeID()) {
    auto arr = static_cast<CFArrayRef>(v);
    for (CFIndex i = 0, n = CFArrayGetCount(arr); i < n; i++) bound(CFArrayGetValueAtIndex(arr, i));
  } else {
    bound(v);
  }
  return out;
}

std::string utf8(CFStringRef s) {
  const char* fast = CFStringGetCStringPtr(s, kCFStringEncodingUTF8);
  if (fast) return fast;
  CFIndex size = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
  std::string out(static_cast<size_t>(size), '\0');
  if (!CFStringGetCString(s, &out[0], size, kCFStringEncodingUTF8)) return "";
  out.resize(strlen(out.c_str()));
  return out;
}

std::string truncate(const std::string& s, size_t max) {
  if (s.size() <= max) return s;
  size_t cut = max;
  // Never split a UTF-8 sequence
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) cut--;
  return s.substr(0, cut);
}

std::optional<std::string> asString(const Ref& v) {
  if (!v) return std::nullopt;
  CFTypeID t = CFGetTypeID(v.get());
  if (t == CFStringGetTypeID()) return utf8(static_cast<CFStringRef>(v.get()));
  if (t == CFURLGetTypeID()) {
    CFStringRef s = CFURLGetString(static_cast<CFURLRef>(v.get()));
    return s ? std::optional<std::string>(utf8(s)) : std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> strAttr(Ctx& ctx, AXUIElementRef el, CFStringRef name) {
  return asString(copyAttr(ctx, el, name));
}

// Empty strings count as absent, for labels and ids
std::optional<std::string> textAttr(Ctx& ctx, AXUIElementRef el, CFStringRef name) {
  auto s = strAttr(ctx, el, name);
  if (s && s->empty()) return std::nullopt;
  return s;
}

// Chrome reports HTML placeholders only as AXPlaceholderValue; never falls back to AXValue, which holds user input
std::optional<std::string> labelOf(Ctx& ctx, AXUIElementRef el) {
  if (auto t = textAttr(ctx, el, kAXTitleAttribute)) return t;
  if (auto d = textAttr(ctx, el, kAXDescriptionAttribute)) return d;
  return textAttr(ctx, el, kAXPlaceholderValueAttribute);
}

std::optional<bool> boolAttr(Ctx& ctx, AXUIElementRef el, CFStringRef name) {
  Ref v = copyAttr(ctx, el, name);
  if (!v) return std::nullopt;
  CFTypeID t = CFGetTypeID(v.get());
  if (t == CFBooleanGetTypeID()) return CFBooleanGetValue(static_cast<CFBooleanRef>(v.get())) != 0;
  if (t == CFNumberGetTypeID()) {
    int n = 0;
    CFNumberGetValue(static_cast<CFNumberRef>(v.get()), kCFNumberIntType, &n);
    return n != 0;
  }
  return std::nullopt;
}

std::string roleOf(Ctx& ctx, AXUIElementRef el) { return strAttr(ctx, el, kAXRoleAttribute).value_or(""); }

bool equal(const Ref& a, const Ref& b) { return a && b && CFEqual(a.get(), b.get()); }

enum class Visit { Descend, Skip, Stop };
using Path = std::vector<std::string>;
using Visitor = std::function<Visit(AXUIElementRef el, const std::string& role, int depth, const Path& ancestors)>;

// Returns false once the walk must stop everywhere (visitor stop, timeout, node budget)
bool walkNode(Ctx& ctx, Budget& b, AXUIElementRef el, int depth, Path& path, const Visitor& visit) {
  if (expired(ctx)) return false;
  // Reached only when the walk still has this node to visit
  if (b.nodes <= 0) {
    b.truncated = true;
    return false;
  }
  b.nodes--;
  std::string role = roleOf(ctx, el);
  Visit v = visit(el, role, depth, path);
  if (v == Visit::Stop) return false;
  if (v == Visit::Skip) return true;
  if (depth >= b.depth) {
    // A leaf at the limit loses nothing; only children left unvisited make the walk partial
    CFIndex count = 0;
    if (!expired(ctx) && AXUIElementGetAttributeValueCount(el, kAXChildrenAttribute, &count) == kAXErrorSuccess &&
        count > 0) {
      b.truncated = true;
    }
    return true;
  }

  Ref kids = copyAttr(ctx, el, kAXChildrenAttribute);
  if (!kids || CFGetTypeID(kids.get()) != CFArrayGetTypeID()) return !ctx.timedOut;
  auto arr = static_cast<CFArrayRef>(kids.get());
  path.push_back(role);
  bool go = true;
  for (CFIndex i = 0, n = CFArrayGetCount(arr); i < n && go; i++) {
    go = walkNode(ctx, b, static_cast<AXUIElementRef>(const_cast<void*>(CFArrayGetValueAtIndex(arr, i))), depth + 1,
                  path, visit);
  }
  path.pop_back();
  return go;
}

// Returns true when the budget cut the walk short, so the result may be incomplete
bool walk(Ctx& ctx, Budget b, AXUIElementRef root, const Visitor& visit) {
  Path path;
  walkNode(ctx, b, root, 0, path, visit);
  return b.truncated;
}

Budget fullBudget() { return {kMaxNodes, kMaxDepth}; }

bool startsWith(const std::string& s, const std::string& prefix) { return s.compare(0, prefix.size(), prefix) == 0; }

std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return s;
}

const std::set<std::string>& controlRoles() {
  static const std::set<std::string> r = {"AXTextField", "AXTextArea", "AXPopUpButton", "AXComboBox", "AXButton",
                                          "AXCheckBox",   "AXRadioButton", "AXMenuButton", "AXSearchField",
                                          "AXIncrementor", "AXDateField", "AXSlider"};
  return r;
}

// Containers that inventory lists but never labels
const std::set<std::string>& inventoryOnlyRoles() {
  static const std::set<std::string> r = {"AXTable", "AXList", "AXTabGroup", "AXForm"};
  return r;
}

bool isSecure(const std::string& role, const std::optional<std::string>& subrole) {
  return role == "AXSecureTextField" || (subrole && *subrole == "AXSecureTextField");
}

// AXNumberOfCharacters avoids copying the whole value across processes; pop-up buttons lack it
std::optional<int> valueLengthOf(Ctx& ctx, AXUIElementRef el) {
  Ref n = copyAttr(ctx, el, kAXNumberOfCharactersAttribute);
  int len = 0;
  if (n && CFGetTypeID(n.get()) == CFNumberGetTypeID() &&
      CFNumberGetValue(static_cast<CFNumberRef>(n.get()), kCFNumberIntType, &len)) {
    return len;
  }
  Ref value = copyAttr(ctx, el, kAXValueAttribute);
  if (value && CFGetTypeID(value.get()) == CFStringGetTypeID()) {
    return static_cast<int>(CFStringGetLength(static_cast<CFStringRef>(value.get())));
  }
  return std::nullopt;
}

ElementInfo describe(Ctx& ctx, AXUIElementRef el, const std::string& role, size_t labelMax) {
  ElementInfo info;
  info.role = role;
  info.subrole = textAttr(ctx, el, kAXSubroleAttribute);
  if (auto id = textAttr(ctx, el, CFSTR("AXDOMIdentifier"))) info.id = truncate(*id, kLabelMax);
  // Tab buttons are labelled with the page title, which can hold patient names
  bool labelled = controlRoles().count(role) && !(info.subrole && *info.subrole == "AXTabButton");
  if (labelled) {
    if (auto label = labelOf(ctx, el)) info.label = truncate(*label, labelMax);
  }
  info.enabled = boolAttr(ctx, el, kAXEnabledAttribute).value_or(true);
  info.focused = boolAttr(ctx, el, kAXFocusedAttribute).value_or(false);
  // Even a password's length is withheld
  if (!isSecure(role, info.subrole)) info.valueLength = valueLengthOf(ctx, el);
  return info;
}

struct App {
  Ref el;
  Ctx ctx;
};

Err openApp(int pid, App& app) {
  if (!AXIsProcessTrusted()) return Err::NotTrusted;
  // kill(2) is safe on any thread; AppKit's running-application list is not reliable off the main thread.
  // EPERM means the process exists but belongs to someone else.
  if (kill(pid, 0) == -1 && errno == ESRCH) return Err::AppNotFound;
  AXUIElementRef el = AXUIElementCreateApplication(pid);
  if (!el) return Err::Failed;
  bound(el);
  app.el = Ref(el);
  return Err::None;
}

Err ctxError(const Ctx& ctx) {
  if (ctx.apiDisabled) return Err::NotTrusted;
  if (ctx.timedOut) return Err::Timeout;
  return Err::None;
}

// Buttons of one dialog, in tree order
struct ButtonRec {
  Ref el;
  std::string ident;
  std::string title;
};

struct DialogHit {
  Dialog info;
  Ref leave;
  Ref stay;
};

bool isWindowChrome(const std::optional<std::string>& sub) {
  return sub && (*sub == "AXCloseButton" || *sub == "AXMinimizeButton" || *sub == "AXZoomButton" ||
                 *sub == "AXFullScreenButton");
}

void collectButtons(Ctx& ctx, Budget b, AXUIElementRef root, std::vector<ButtonRec>& out, bool* sawBrowserUi) {
  walk(ctx, b, root, [&](AXUIElementRef el, const std::string& role, int, const Path&) {
    if (sawBrowserUi && (role == "AXToolbar" || role == "AXWebArea")) {
      *sawBrowserUi = true;
      return Visit::Stop;
    }
    if (role == "AXButton" && !isWindowChrome(textAttr(ctx, el, kAXSubroleAttribute))) {
      ButtonRec r;
      r.ident = strAttr(ctx, el, CFSTR("AXIdentifier")).value_or("");
      r.title = textAttr(ctx, el, kAXTitleAttribute).value_or(textAttr(ctx, el, kAXDescriptionAttribute).value_or(""));
      r.el = Ref::retain(el);
      out.push_back(std::move(r));
    }
    return Visit::Descend;
  });
}

// Chrome: action-button-1/-2 are the first and cancel buttons whatever the locale, but a
// JS confirm() uses the same ids, so the first button's English title tells them apart.
// Firefox: the two buttons are told apart by English title only.
DialogHit evaluateDialog(std::vector<ButtonRec>& buttons) {
  DialogHit hit;
  Ref chromeStay;
  bool chromeLeave = false;
  for (auto& b : buttons) {
    std::string title = lower(b.title);
    if (b.ident == "action-button-1" && (title == "leave" || title == "reload")) {
      chromeLeave = true;
      hit.leave = Ref::retain(b.el.get());
    } else if (b.ident == "action-button-2") {
      chromeStay = Ref::retain(b.el.get());
    } else if (title == "leave page") {
      hit.leave = Ref::retain(b.el.get());
    } else if (title == "stay on page") {
      hit.stay = Ref::retain(b.el.get());
    }
  }
  if (chromeLeave && chromeStay) hit.stay = std::move(chromeStay);

  if (hit.leave) {
    hit.info.kind = DialogKind::Leave;
    hit.info.hasLeave = true;
    hit.info.hasStay = static_cast<bool>(hit.stay);
  } else {
    hit.info.kind = DialogKind::Other;
    hit.leave.reset();
    hit.stay.reset();
  }
  hit.info.buttonCount = static_cast<int>(buttons.size());
  return hit;
}

// Ignored: a non-modal dialog-like window (extension or password-manager bubble). It is
// neither the browser window nor a dialog that blocks the page.
enum class WinKind { Browser, Dialog, Ignored };

// A window counts as a dialog only when it is modal, small and free of browser UI: Chrome
// reports its main window with a dialog subrole at times, and its non-modal bubbles use
// the same subrole as the real leave dialog.
WinKind classifyWindow(Ctx& ctx, AXUIElementRef win, DialogHit* dialogOut) {
  auto sub = textAttr(ctx, win, kAXSubroleAttribute);
  bool modal = boolAttr(ctx, win, CFSTR("AXModal")).value_or(false);
  bool dialogLike = modal || (sub && (*sub == "AXDialog" || *sub == "AXSystemDialog" || *sub == "AXFloatingWindow" ||
                                      *sub == "AXSheet"));
  if (!dialogLike) return WinKind::Browser;
  if (!modal && sub && *sub == "AXFloatingWindow") return WinKind::Ignored;

  std::vector<ButtonRec> buttons;
  bool sawBrowserUi = false;
  collectButtons(ctx, {kDialogNodes, kDialogDepth}, win, buttons, &sawBrowserUi);
  if (sawBrowserUi) return WinKind::Browser;
  if (!modal) return WinKind::Ignored;
  if (buttons.empty()) return WinKind::Browser;
  if (dialogOut) *dialogOut = evaluateDialog(buttons);
  return WinKind::Dialog;
}

struct Primary {
  Ref window;
  bool visible = false;
  Ref mainWeb;
  Ref addressEl;
  std::vector<DialogHit> dialogs;  // in-window dialogs and separate dialog windows
  bool dialogAmbiguous = false;    // a dialog window sat over the primary and another browser window
  bool truncated = false;          // the window walk hit its budget
};

bool isPageUrl(const std::string& url) {
  return startsWith(url, "http://") || startsWith(url, "https://") || startsWith(url, "view-source:http");
}

std::optional<CGRect> frameOf(Ctx& ctx, AXUIElementRef el) {
  Ref pos = copyAttr(ctx, el, kAXPositionAttribute);
  Ref size = copyAttr(ctx, el, kAXSizeAttribute);
  if (!pos || !size || CFGetTypeID(pos.get()) != AXValueGetTypeID() || CFGetTypeID(size.get()) != AXValueGetTypeID()) {
    return std::nullopt;
  }
  CGPoint p;
  CGSize sz;
  if (!AXValueGetValue(static_cast<AXValueRef>(pos.get()), kAXValueTypeCGPoint, &p) ||
      !AXValueGetValue(static_cast<AXValueRef>(size.get()), kAXValueTypeCGSize, &sz)) {
    return std::nullopt;
  }
  return CGRectMake(p.x, p.y, sz.width, sz.height);
}

std::optional<CGPoint> centreOf(Ctx& ctx, AXUIElementRef el) {
  auto f = frameOf(ctx, el);
  if (!f) return std::nullopt;
  return CGPointMake(CGRectGetMidX(*f), CGRectGetMidY(*f));
}

std::vector<CGRect> shownFrames(Ctx& ctx, const std::vector<Ref>& windows) {
  std::vector<CGRect> out;
  for (auto& w : windows) {
    if (boolAttr(ctx, w.el(), kAXMinimizedAttribute).value_or(false)) continue;
    if (auto f = frameOf(ctx, w.el())) out.push_back(*f);
  }
  return out;
}

struct DialogWindow {
  Ref window;
  DialogHit hit;
};

// Chrome's tab-modal dialogs are child windows that AX lists as top-level windows with no
// link back to their browser window, so position is the tie: the dialog's centre must lie
// inside the primary window (the centre tolerates a dialog that overhangs a small window).
// A dialog that is the app's focused window belongs to the window the user is on and wins
// outright. Any other dialog counts only when no other browser window contains its centre
// as well, so overlapping windows never lend the primary another window's dialog.
void tieDialogs(Ctx& ctx, Primary& out, const CGRect& primary, std::vector<DialogWindow>& found,
                const std::vector<Ref>& otherBrowsers, const Ref& focusedWindow) {
  std::optional<std::vector<CGRect>> others;
  for (auto& d : found) {
    auto c = centreOf(ctx, d.window.el());
    if (!c || !CGRectContainsPoint(primary, *c)) continue;
    if (equal(d.window, focusedWindow)) {
      out.dialogs.clear();
      out.dialogAmbiguous = false;
      out.dialogs.push_back(std::move(d.hit));
      return;
    }
    if (!others) others = shownFrames(ctx, otherBrowsers);
    bool shared = std::any_of(others->begin(), others->end(), [&](const CGRect& r) { return CGRectContainsPoint(r, *c); });
    if (shared) {
      out.dialogAmbiguous = true;
    } else {
      out.dialogs.push_back(std::move(d.hit));
    }
  }
}

// Finds the focused browser window and the dialogs tied to it. Page content is never entered.
Err scanApp(App& app, Primary& out, bool needBrowserUi) {
  Ctx& ctx = app.ctx;
  Ref windows = copyAttr(ctx, app.el.el(), kAXWindowsAttribute);
  if (Err e = ctxError(ctx); e != Err::None) return e;
  CFArrayRef list = windows && CFGetTypeID(windows.get()) == CFArrayGetTypeID() ? static_cast<CFArrayRef>(windows.get())
                                                                               : nullptr;

  Ref focusedWindow = copyAttr(ctx, app.el.el(), kAXFocusedWindowAttribute);
  Ref mainWindow = copyAttr(ctx, app.el.el(), kAXMainWindowAttribute);
  for (const Ref* c : {&focusedWindow, &mainWindow}) {
    if (!*c || out.window) continue;
    if (classifyWindow(ctx, c->el(), nullptr) == WinKind::Browser) out.window = Ref::retain(c->get());
  }

  if (list && out.window) {
    std::vector<DialogWindow> found;
    std::vector<Ref> otherBrowsers;
    for (CFIndex i = 0, n = CFArrayGetCount(list); i < n; i++) {
      Ref w = Ref::retain(CFArrayGetValueAtIndex(list, i));
      if (CFEqual(w.get(), out.window.get())) {
        out.visible = !boolAttr(ctx, w.el(), kAXMinimizedAttribute).value_or(false);
        continue;
      }
      DialogWindow d;
      WinKind kind = classifyWindow(ctx, w.el(), &d.hit);
      if (kind == WinKind::Browser) {
        otherBrowsers.push_back(std::move(w));
      } else if (kind == WinKind::Dialog) {
        d.window = std::move(w);
        found.push_back(std::move(d));
      }
    }
    if (!found.empty()) {
      if (auto primaryFrame = frameOf(ctx, out.window.el())) {
        tieDialogs(ctx, out, *primaryFrame, found, otherBrowsers, focusedWindow);
      }
    }
  }
  if (Err e = ctxError(ctx); e != Err::None) return e;
  if (!out.window || !needBrowserUi) return Err::None;

  Ref toolbarField;
  Ref domIdField;
  std::vector<Ref> tabGroups;
  Visitor visit = [&](AXUIElementRef el, const std::string& role, int, const Path& path) {
    // The tab strip grows with every open tab and never holds the page; it is only
    // searched when the page was not found elsewhere
    if (role == "AXTabGroup") {
      tabGroups.push_back(Ref::retain(el));
      return Visit::Skip;
    }
    if (role == "AXWebArea") {
      auto domId = textAttr(ctx, el, CFSTR("AXDOMIdentifier"));
      if (domId && *domId == "commonDialogWindow") {
        std::vector<ButtonRec> buttons;
        collectButtons(ctx, {kDialogNodes, kDialogDepth}, el, buttons, nullptr);
        out.dialogs.push_back(evaluateDialog(buttons));
      } else if (!out.mainWeb) {
        auto url = strAttr(ctx, el, kAXURLAttribute);
        if (url && isPageUrl(*url)) out.mainWeb = Ref::retain(el);
      }
      return Visit::Skip;
    }
    if (role == "AXTextField" || role == "AXComboBox") {
      auto domId = textAttr(ctx, el, CFSTR("AXDOMIdentifier"));
      if (domId && *domId == "urlbar-input") {
        if (!domIdField) domIdField = Ref::retain(el);
      } else if (role == "AXTextField" && !toolbarField) {
        for (auto& a : path) {
          if (a == "AXToolbar") {
            toolbarField = Ref::retain(el);
            break;
          }
        }
      }
    }
    return Visit::Descend;
  };
  out.truncated = walk(ctx, fullBudget(), out.window.el(), visit);
  // Safari keeps its pages inside a tab group. Walking one may queue nested groups, so the
  // vector can grow (and reallocate) while it is iterated.
  for (size_t i = 0; i < tabGroups.size() && !out.mainWeb; i++) {
    Ref group = Ref::retain(tabGroups[i].get());
    Visitor inner = [&](AXUIElementRef el, const std::string& role, int depth, const Path& path) {
      if (depth == 0) return Visit::Descend;
      return visit(el, role, depth, path);
    };
    if (walk(ctx, fullBudget(), group.el(), inner)) out.truncated = true;
  }
  out.addressEl = domIdField ? std::move(domIdField) : std::move(toolbarField);
  return ctxError(ctx);
}

struct GenState {
  Ref last;
  int gen = 0;
};

// The counter lives here because it must survive between observe calls
int generationFor(int pid, const Ref& web) {
  static std::mutex mu;
  static auto* states = new std::map<int, GenState>();
  std::lock_guard<std::mutex> lock(mu);
  GenState& s = (*states)[pid];
  if (!s.last || !CFEqual(s.last.get(), web.get())) {
    s.last = Ref::retain(web.get());
    s.gen += 1;
  }
  return s.gen;
}

const DialogHit* pickDialog(const std::vector<DialogHit>& hits) {
  const DialogHit* other = nullptr;
  for (auto& h : hits) {
    if (h.info.kind == DialogKind::Leave) return &h;
    if (!other) other = &h;
  }
  return other;
}

// Pages differ on whether the label lands in title, description or placeholder
// A prefix tolerates labels that carry trailing state, such as an open dropdown's options or a changing weekday
bool labelMatches(Ctx& ctx, AXUIElementRef el, const Query& q) {
  std::string want = trim(q.label);
  for (CFStringRef attr : {kAXTitleAttribute, kAXDescriptionAttribute, kAXPlaceholderValueAttribute}) {
    auto text = textAttr(ctx, el, attr);
    if (!text) continue;
    std::string have = trim(*text);
    if (q.labelPrefix ? startsWith(have, want) : have == want) return true;
  }
  return false;
}

bool matches(Ctx& ctx, const Query& q, AXUIElementRef el, const std::string& role) {
  if (q.kind == Query::Kind::RoleLabel) return role == q.role && labelMatches(ctx, el, q);
  auto id = textAttr(ctx, el, CFSTR("AXDOMIdentifier"));
  if (!id) return false;
  return q.kind == Query::Kind::Id ? *id == q.id : startsWith(*id, q.id);
}

struct Match {
  Ref el;
  ElementInfo info;
};

// One pre-order pass: keeps the last nth candidates, snapshots the nth-nearest when the anchor shows up,
// and keeps walking only to catch a second anchor
Err findAnchored(App& app, const Primary& p, const Query& q, std::vector<Match>& out) {
  std::deque<Ref> recent;
  Ref picked;
  int anchors = 0;
  bool truncated = p.truncated && !p.mainWeb;
  if (p.mainWeb) {
    truncated = walk(app.ctx, fullBudget(), p.mainWeb.el(), [&](AXUIElementRef el, const std::string& role, int, const Path&) {
      auto id = textAttr(app.ctx, el, CFSTR("AXDOMIdentifier"));
      if (id && *id == q.anchorId) {
        if (++anchors > 1) return Visit::Stop;
        if (recent.size() == static_cast<size_t>(q.nth)) picked = Ref::retain(recent.front().get());
        return Visit::Descend;
      }
      if (anchors == 0 && role == q.role && (!q.hasLabel || labelMatches(app.ctx, el, q))) {
        recent.push_back(Ref::retain(el));
        if (recent.size() > static_cast<size_t>(q.nth)) recent.pop_front();
      }
      return Visit::Descend;
    });
  }
  if (Err e = ctxError(app.ctx); e != Err::None) return e;
  if (anchors > 1) return Err::Ambiguous;
  // A second anchor could sit past the cut
  if (truncated) return Err::Truncated;
  if (anchors == 0 || !picked) return Err::NotFound;
  out.push_back({Ref::retain(picked.get()), describe(app.ctx, picked.el(), q.role, kLabelMax)});
  return ctxError(app.ctx);
}

// Searches only inside the main web area. A walk cut short by the budget rejects
// rather than passing off a partial list as complete.
Err findIn(App& app, const Query& q, size_t limit, std::vector<Match>& out) {
  Primary p;
  if (Err e = scanApp(app, p, true); e != Err::None) return e;
  if (!p.window) return Err::NoWindow;
  if (q.kind == Query::Kind::Anchored) return findAnchored(app, p, q, out);
  bool truncated = p.truncated && !p.mainWeb;
  if (p.mainWeb) {
    truncated = walk(app.ctx, fullBudget(), p.mainWeb.el(), [&](AXUIElementRef el, const std::string& role, int, const Path&) {
      if (matches(app.ctx, q, el, role)) {
        out.push_back({Ref::retain(el), describe(app.ctx, el, role, kLabelMax)});
        if (out.size() >= limit) return Visit::Stop;
      }
      return Visit::Descend;
    });
  }
  if (Err e = ctxError(app.ctx); e != Err::None) return e;
  return truncated ? Err::Truncated : Err::None;
}

bool focusedIs(App& app, const Ref& el) {
  Ref f = copyAttr(app.ctx, app.el.el(), kAXFocusedUIElementAttribute);
  return equal(f, el);
}

template <typename F>
Err guarded(F f) {
  @autoreleasepool {
    return f();
  }
}

}  // namespace

bool isTrusted() { return AXIsProcessTrusted(); }

Err observe(int pid, Observation& out) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    Ctx& ctx = app.ctx;
    out.frontmost = boolAttr(ctx, app.el.el(), kAXFrontmostAttribute).value_or(false);

    Primary p;
    if (Err e = scanApp(app, p, true); e != Err::None) return e;
    out.windowVisible = p.window && p.visible;
    out.truncated = p.truncated;
    if (const DialogHit* d = pickDialog(p.dialogs)) out.dialog = d->info;

    if (p.addressEl) {
      if (auto v = strAttr(ctx, p.addressEl.el(), kAXValueAttribute)) out.addressBarUrl = *v;
    }
    if (p.mainWeb) {
      Page page;
      page.url = strAttr(ctx, p.mainWeb.el(), kAXURLAttribute).value_or("");
      // Chrome puts the title in AXTitle, Firefox in AXDescription
      page.title = textAttr(ctx, p.mainWeb.el(), kAXTitleAttribute)
                       .value_or(textAttr(ctx, p.mainWeb.el(), kAXDescriptionAttribute).value_or(""));
      page.loaded = boolAttr(ctx, p.mainWeb.el(), CFSTR("AXLoaded")).value_or(false);
      page.busy = boolAttr(ctx, p.mainWeb.el(), CFSTR("AXElementBusy")).value_or(false);
      page.generation = generationFor(pid, p.mainWeb);
      out.page = page;
    }

    Ref focused = copyAttr(ctx, app.el.el(), kAXFocusedUIElementAttribute);
    if (focused) out.focused = describe(ctx, focused.el(), roleOf(ctx, focused.el()), kLabelMax);
    return ctxError(ctx);
  });
}

Err find(int pid, const Query& q, std::vector<ElementInfo>& out) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    std::vector<Match> matches;
    if (Err e = findIn(app, q, 200, matches); e != Err::None) return e;
    for (auto& m : matches) out.push_back(m.info);
    return Err::None;
  });
}

Err focus(int pid, const Query& q, bool& focusedMatches) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    std::vector<Match> found;
    if (Err e = findIn(app, q, 2, found); e != Err::None) return e;
    if (found.empty()) return Err::NotFound;
    if (found.size() > 1) return Err::Ambiguous;
    if (expired(app.ctx)) return Err::Timeout;
    AXError r = AXUIElementSetAttributeValue(found[0].el.el(), kAXFocusedAttribute, kCFBooleanTrue);
    if (r == kAXErrorCannotComplete) return Err::Timeout;
    if (r != kAXErrorSuccess) return Err::Failed;
    // Focus lands asynchronously in the browser
    for (int i = 0; i < 10 && !focusedMatches; i++) {
      focusedMatches = focusedIs(app, found[0].el);
      if (!focusedMatches) std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    return ctxError(app.ctx);
  });
}

Err focusDocument(int pid, bool& focusedMatches) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    Primary p;
    if (Err e = scanApp(app, p, true); e != Err::None) return e;
    if (!p.window) return Err::NoWindow;
    if (!p.mainWeb) return p.truncated ? Err::Truncated : Err::NotFound;
    if (expired(app.ctx)) return Err::Timeout;
    AXError r = AXUIElementSetAttributeValue(p.mainWeb.el(), kAXFocusedAttribute, kCFBooleanTrue);
    if (r == kAXErrorCannotComplete) return Err::Timeout;
    if (r != kAXErrorSuccess) return Err::Failed;
    for (int i = 0; i < 10 && !focusedMatches; i++) {
      Ref f = copyAttr(app.ctx, app.el.el(), kAXFocusedUIElementAttribute);
      // Focus may land on the web area or on a descendant of it
      for (int up = 0; f && up < kMaxDepth && !focusedMatches; up++) {
        focusedMatches = equal(f, p.mainWeb);
        f = copyAttr(app.ctx, f.el(), kAXParentAttribute);
      }
      if (!focusedMatches) std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    return ctxError(app.ctx);
  });
}

Err readValue(int pid, const Query& q, std::optional<std::string>& value) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    std::vector<Match> found;
    if (Err e = findIn(app, q, 2, found); e != Err::None) return e;
    if (found.empty()) return Err::NotFound;
    if (found.size() > 1) return Err::Ambiguous;
    // A password field never gives up its value
    if (!isSecure(found[0].info.role, found[0].info.subrole)) {
      value = strAttr(app.ctx, found[0].el.el(), kAXValueAttribute);
    }
    return ctxError(app.ctx);
  });
}

Err pressDialogButton(int pid, DialogButton which, bool& pressed) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    Primary p;
    if (Err e = scanApp(app, p, true); e != Err::None) return e;
    const DialogHit* d = pickDialog(p.dialogs);
    // Only the browser's own leave dialog on the primary window is ever pressed
    if (!d || d->info.kind != DialogKind::Leave) return p.dialogAmbiguous ? Err::Ambiguous : Err::NotFound;
    const Ref& button = which == DialogButton::Leave ? d->leave : d->stay;
    if (!button) return Err::NotFound;
    if (expired(app.ctx)) return Err::Timeout;
    AXError r = AXUIElementPerformAction(button.el(), kAXPressAction);
    if (r == kAXErrorCannotComplete) return Err::Timeout;
    pressed = r == kAXErrorSuccess;
    return Err::None;
  });
}

Err inventory(int pid, Inventory& out) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    app.ctx.deadline = std::chrono::steady_clock::now() + kInventoryDeadline;
    Primary p;
    if (Err e = scanApp(app, p, true); e != Err::None) return e;
    if (!p.window) return Err::NoWindow;
    if (!p.mainWeb) return p.truncated ? Err::Truncated : Err::NotFound;
    bool cut = walk(app.ctx, fullBudget(), p.mainWeb.el(), [&](AXUIElementRef el, const std::string& role, int depth, const Path&) {
      bool control = controlRoles().count(role) > 0;
      if (!control && !inventoryOnlyRoles().count(role)) return Visit::Descend;
      ElementInfo info = describe(app.ctx, el, role, kInventoryLabelMax);
      info.depth = depth;
      out.items.push_back(std::move(info));
      return Visit::Descend;
    });
    if (app.ctx.apiDisabled) return Err::NotTrusted;
    out.truncated = cut || app.ctx.timedOut;
    return Err::None;
  });
}

Err setManualAccessibility(int pid, int& axError) {
  return guarded([&]() -> Err {
    App app;
    if (Err e = openApp(pid, app); e != Err::None) return e;
    axError = static_cast<int>(AXUIElementSetAttributeValue(app.el.el(), CFSTR("AXManualAccessibility"), kCFBooleanTrue));
    return Err::None;
  });
}

}  // namespace native
}  // namespace ax

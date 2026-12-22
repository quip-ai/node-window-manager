// Accessibility sensor for browsers on Windows, over the COM UI Automation
// client. Mirrors ax_macos.mm: reads only the browser's foreground window and any
// dialog windows, enters page content only for find/inventory, walks the control view
// except for id lookups, which search the raw view (see findInRawView).
// Not compiled or run in development; see the assumptions listed with the piece.
#include <windows.h>

#include <UIAutomation.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <algorithm>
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

#pragma comment(lib, "dwmapi.lib")

namespace ax {
namespace native {
namespace {

using Microsoft::WRL::ComPtr;
using Elem = ComPtr<IUIAutomationElement>;

constexpr int kMaxDepth = 40;
constexpr int kMaxNodes = 20000;
constexpr int kDialogDepth = 8;
constexpr int kDialogNodes = 120;
constexpr ULONGLONG kCallDeadlineMs = 5000;
constexpr DWORD kProviderTimeoutMs = 1500;
constexpr DWORD kIdSearchTimeoutMs = 4000;
constexpr ULONGLONG kDescribeReserveMs = 500;
constexpr ULONGLONG kMinIdSearchMs = 1000;
constexpr size_t kLabelMax = 80;
constexpr size_t kInventoryLabelMax = 40;
constexpr HRESULT kUiaTimeout = static_cast<HRESULT>(0x80131505L);
// PropertyConditionFlags_MatchSubstring, which some SDK headers do not name
constexpr int kMatchSubstring = 0x2;

// Owns a BSTR returned by UIA, or one made here to pass in
class Bstr {
 public:
  Bstr() = default;
  explicit Bstr(const std::string& utf8) {
    int len = static_cast<int>(utf8.size());
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), len, nullptr, 0);
    b_ = SysAllocStringLen(nullptr, static_cast<UINT>(wlen));
    if (b_ && wlen > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), len, b_, wlen);
  }
  Bstr(const Bstr&) = delete;
  Bstr& operator=(const Bstr&) = delete;
  ~Bstr() { SysFreeString(b_); }
  BSTR* put() {
    SysFreeString(b_);
    b_ = nullptr;
    return &b_;
  }
  std::string utf8() const {
    if (!b_) return "";
    int wlen = static_cast<int>(SysStringLen(b_));
    if (wlen == 0) return "";
    int len = WideCharToMultiByte(CP_UTF8, 0, b_, wlen, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, b_, wlen, &out[0], len, nullptr, nullptr);
    return out;
  }
  int length() const { return b_ ? static_cast<int>(SysStringLen(b_)) : 0; }
  BSTR get() const { return b_; }

 private:
  BSTR b_ = nullptr;
};

// COM must be initialised on the worker thread that makes the calls
class ComScope {
 public:
  ComScope() { initialised_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
  ~ComScope() {
    if (initialised_) CoUninitialize();
  }

 private:
  bool initialised_ = false;
};

struct Session {
  ComPtr<IUIAutomation> uia;
  ComPtr<IUIAutomationTreeWalker> walker;
  ULONGLONG deadline = 0;
  bool timedOut = false;
  bool incomplete = false;
  // A step to a child or sibling failed, as when the page redraws mid-walk
  bool walkBroken = false;

  bool expired() {
    if (GetTickCount64() > deadline) timedOut = true;
    return timedOut;
  }
  HRESULT note(HRESULT hr) {
    if (hr == kUiaTimeout) timedOut = true;
    return hr;
  }
};

Err openSession(Session& s) {
  HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation),
                                reinterpret_cast<void**>(s.uia.GetAddressOf()));
  if (FAILED(hr) || !s.uia) return Err::Failed;
#ifdef __IUIAutomation6_INTERFACE_DEFINED__
  // Bounds calls into a hung browser; older systems keep UIA's defaults
  ComPtr<IUIAutomation6> uia6;
  if (SUCCEEDED(s.uia.As(&uia6))) {
    uia6->put_ConnectionTimeout(kProviderTimeoutMs);
    uia6->put_TransactionTimeout(kProviderTimeoutMs);
  }
#endif
  if (FAILED(s.uia->get_ControlViewWalker(s.walker.GetAddressOf())) || !s.walker) return Err::Failed;
  s.deadline = GetTickCount64() + kCallDeadlineMs;
  return Err::None;
}

Err processAlive(int pid) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (!h) return Err::AppNotFound;
  DWORD code = 0;
  bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
  CloseHandle(h);
  return alive ? Err::None : Err::AppNotFound;
}

std::string truncate(const std::string& s, size_t max) {
  if (s.size() <= max) return s;
  size_t cut = max;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) cut--;
  return s.substr(0, cut);
}

std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return s;
}

bool startsWith(const std::string& s, const std::string& prefix) { return s.compare(0, prefix.size(), prefix) == 0; }

// UIA control types reported under the macOS AX role names the rest of Mercury uses
std::string roleName(CONTROLTYPEID t) {
  switch (t) {
    case UIA_ButtonControlTypeId: return "AXButton";
    case UIA_MenuItemControlTypeId: return "AXMenuItem";
    case UIA_SplitButtonControlTypeId: return "AXMenuButton";
    case UIA_CheckBoxControlTypeId: return "AXCheckBox";
    case UIA_ComboBoxControlTypeId: return "AXComboBox";
    case UIA_EditControlTypeId: return "AXTextField";
    case UIA_HyperlinkControlTypeId: return "AXLink";
    case UIA_ListControlTypeId: return "AXList";
    case UIA_TabControlTypeId: return "AXTabGroup";
    case UIA_TabItemControlTypeId: return "AXRadioButton";
    case UIA_TextControlTypeId: return "AXStaticText";
    case UIA_ToolBarControlTypeId: return "AXToolbar";
    case UIA_DocumentControlTypeId: return "AXWebArea";
    case UIA_WindowControlTypeId: return "AXWindow";
    case UIA_TableControlTypeId:
    case UIA_DataGridControlTypeId: return "AXTable";
    case UIA_RadioButtonControlTypeId: return "AXRadioButton";
    case UIA_SpinnerControlTypeId: return "AXIncrementor";
    case UIA_SliderControlTypeId: return "AXSlider";
    case UIA_ImageControlTypeId: return "AXImage";
    case UIA_GroupControlTypeId:
    case UIA_PaneControlTypeId:
    case UIA_CustomControlTypeId: return "AXGroup";
    default: return "AXUnknown";
  }
}

const std::set<std::string>& controlRoles() {
  static const std::set<std::string> r = {"AXTextField", "AXPopUpButton", "AXComboBox", "AXButton", "AXCheckBox",
                                          "AXRadioButton", "AXMenuButton", "AXIncrementor", "AXSlider"};
  return r;
}

const std::set<std::string>& inventoryOnlyRoles() {
  static const std::set<std::string> r = {"AXTable", "AXList", "AXTabGroup"};
  return r;
}

// Chrome exposes a select as a combo box where macOS says pop up button
bool roleMatches(const std::string& want, const std::string& have) {
  if (want == have) return true;
  return (want == "AXPopUpButton" && have == "AXComboBox") || (want == "AXComboBox" && have == "AXPopUpButton");
}

CONTROLTYPEID controlType(Session& s, IUIAutomationElement* el) {
  CONTROLTYPEID t = 0;
  s.note(el->get_CurrentControlType(&t));
  return t;
}

std::string roleOf(Session& s, IUIAutomationElement* el) { return roleName(controlType(s, el)); }

std::optional<std::string> nameOf(Session& s, IUIAutomationElement* el) {
  Bstr b;
  if (FAILED(s.note(el->get_CurrentName(b.put())))) return std::nullopt;
  std::string out = b.utf8();
  if (out.empty()) return std::nullopt;
  return out;
}

// Chromium reports an input's placeholder as HelpText. macOS gives it as the
// label when nothing else does, so a box found by placeholder there must be
// found by HelpText here.
std::optional<std::string> helpTextOf(Session& s, IUIAutomationElement* el) {
  Bstr b;
  if (FAILED(s.note(el->get_CurrentHelpText(b.put())))) return std::nullopt;
  std::string out = b.utf8();
  if (out.empty()) return std::nullopt;
  return out;
}

std::optional<std::string> labelOf(Session& s, IUIAutomationElement* el) {
  if (auto name = nameOf(s, el)) return name;
  return helpTextOf(s, el);
}

std::optional<std::string> autoIdOf(Session& s, IUIAutomationElement* el) {
  Bstr b;
  if (FAILED(s.note(el->get_CurrentAutomationId(b.put())))) return std::nullopt;
  std::string out = b.utf8();
  if (out.empty()) return std::nullopt;
  return out;
}

bool isPassword(Session& s, IUIAutomationElement* el) {
  BOOL pw = FALSE;
  s.note(el->get_CurrentIsPassword(&pw));
  return pw != FALSE;
}

// The one place a field's text is read; callers decide whether it may leave native code
std::optional<std::string> valueOf(Session& s, IUIAutomationElement* el) {
  ComPtr<IUIAutomationValuePattern> vp;
  HRESULT hr = s.note(el->GetCurrentPatternAs(UIA_ValuePatternId, __uuidof(IUIAutomationValuePattern),
                                              reinterpret_cast<void**>(vp.GetAddressOf())));
  if (FAILED(hr) || !vp) return std::nullopt;
  Bstr b;
  if (FAILED(s.note(vp->get_CurrentValue(b.put())))) return std::nullopt;
  return b.utf8();
}

std::optional<int> valueLengthOf(Session& s, IUIAutomationElement* el) {
  if (isPassword(s, el)) return std::nullopt;
  ComPtr<IUIAutomationValuePattern> vp;
  HRESULT hr = s.note(el->GetCurrentPatternAs(UIA_ValuePatternId, __uuidof(IUIAutomationValuePattern),
                                              reinterpret_cast<void**>(vp.GetAddressOf())));
  if (FAILED(hr) || !vp) return std::nullopt;
  Bstr b;
  if (FAILED(s.note(vp->get_CurrentValue(b.put())))) return std::nullopt;
  return b.length();
}

ElementInfo describe(Session& s, IUIAutomationElement* el, const std::string& role, size_t labelMax) {
  ElementInfo info;
  info.role = role;
  CONTROLTYPEID t = controlType(s, el);
  bool tabButton = t == UIA_TabItemControlTypeId;
  if (tabButton) info.subrole = "AXTabButton";
  if (auto id = autoIdOf(s, el)) info.id = truncate(*id, kLabelMax);
  // Tab labels are page titles, which can hold patient names
  if (controlRoles().count(role) && !tabButton) {
    if (auto label = labelOf(s, el)) info.label = truncate(*label, labelMax);
  }
  BOOL b = TRUE;
  s.note(el->get_CurrentIsEnabled(&b));
  info.enabled = b != FALSE;
  b = FALSE;
  s.note(el->get_CurrentHasKeyboardFocus(&b));
  info.focused = b != FALSE;
  info.valueLength = valueLengthOf(s, el);
  return info;
}

enum class Visit { Descend, Skip, Stop };
using Path = std::vector<std::string>;
using Visitor = std::function<Visit(const Elem& el, const std::string& role, int depth, const Path& ancestors)>;

struct Budget {
  int nodes;
  int depth;
};

bool walkNode(Session& s, Budget& b, const Elem& el, int depth, Path& path, const Visitor& visit) {
  if (b.nodes <= 0) s.incomplete = true;
  if (s.expired() || b.nodes <= 0) return false;
  if (depth > b.depth) return true;
  b.nodes--;
  std::string role = roleOf(s, el.Get());
  Visit v = visit(el, role, depth, path);
  if (v == Visit::Stop) return false;
  if (v == Visit::Skip) return true;

  // A list redrawing mid-walk drops elements, and the rest of the siblings with them
  Elem child;
  if (FAILED(s.note(s.walker->GetFirstChildElement(el.Get(), child.GetAddressOf())))) s.walkBroken = true;
  path.push_back(role);
  bool go = true;
  while (go && child) {
    go = walkNode(s, b, child, depth + 1, path, visit);
    if (!go) break;
    Elem next;
    if (FAILED(s.note(s.walker->GetNextSiblingElement(child.Get(), next.GetAddressOf())))) s.walkBroken = true;
    child = next;
  }
  path.pop_back();
  return go;
}

void walk(Session& s, Budget b, const Elem& root, const Visitor& visit) {
  Path path;
  walkNode(s, b, root, 0, path, visit);
}

Budget fullBudget() { return {kMaxNodes, kMaxDepth}; }

Err sessionError(const Session& s) { return s.timedOut ? Err::Timeout : Err::None; }

struct ButtonRec {
  Elem el;
  std::string title;
};

struct DialogHit {
  Dialog info;
  Elem leave;
  Elem stay;
};

void collectButtons(Session& s, Budget b, const Elem& root, std::vector<ButtonRec>& out, bool* sawBrowserUi) {
  walk(s, b, root, [&](const Elem& el, const std::string& role, int, const Path&) {
    if (sawBrowserUi && (role == "AXToolbar" || role == "AXWebArea")) {
      *sawBrowserUi = true;
      return Visit::Stop;
    }
    if (role == "AXButton") {
      ButtonRec r;
      r.el = el;
      r.title = nameOf(s, el.Get()).value_or("");
      out.push_back(std::move(r));
    }
    return Visit::Descend;
  });
}

// Names are English only: the dialog buttons have no stable id to match on
DialogHit evaluateDialog(std::vector<ButtonRec>& buttons) {
  DialogHit hit;
  for (auto& b : buttons) {
    std::string t = lower(trim(b.title));
    if (t == "leave" || t == "reload" || t == "leave page") {
      if (!hit.leave) hit.leave = b.el;
    } else if (t == "cancel" || t == "stay on page" || t == "stay") {
      if (!hit.stay) hit.stay = b.el;
    }
  }
  hit.info.buttonCount = static_cast<int>(buttons.size());
  if (hit.leave) {
    hit.info.kind = DialogKind::Leave;
    hit.info.hasLeave = true;
    hit.info.hasStay = static_cast<bool>(hit.stay);
  } else {
    hit.info.kind = DialogKind::Other;
    hit.stay.Reset();
  }
  return hit;
}

struct TopWindow {
  HWND hwnd;
  bool owned;
};

struct EnumState {
  DWORD pid;
  std::vector<TopWindow> windows;
};

bool windowShown(HWND h) {
  if (!IsWindowVisible(h) || IsIconic(h)) return false;
  DWORD cloaked = 0;
  // Windows on another virtual desktop are cloaked, not hidden
  if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) return false;
  return true;
}

// Top-down Z order, so the first unowned window is the one in front
std::vector<TopWindow> topWindows(DWORD pid) {
  EnumState st{pid, {}};
  EnumWindows(
      [](HWND h, LPARAM lp) -> BOOL {
        auto* st = reinterpret_cast<EnumState*>(lp);
        DWORD wpid = 0;
        GetWindowThreadProcessId(h, &wpid);
        if (wpid == st->pid && windowShown(h)) st->windows.push_back({h, GetWindow(h, GW_OWNER) != nullptr});
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&st));
  return st.windows;
}

struct Primary {
  HWND hwnd = nullptr;
  bool visible = false;
  Elem window;
  Elem mainDoc;
  Elem addressEl;
  std::vector<DialogHit> dialogs;
};

bool isPageUrl(const std::string& url) {
  return startsWith(url, "http://") || startsWith(url, "https://") || startsWith(url, "view-source:http");
}

bool sameElement(Session& s, IUIAutomationElement* a, IUIAutomationElement* b) {
  BOOL same = FALSE;
  s.note(s.uia->CompareElements(a, b, &same));
  return same != FALSE;
}

Err scanApp(Session& s, int pid, Primary& out, bool needBrowserUi) {
  auto wins = topWindows(static_cast<DWORD>(pid));

  HWND fg = GetForegroundWindow();
  for (auto& w : wins) {
    if (!w.owned && w.hwnd == fg) out.hwnd = w.hwnd;
  }
  if (!out.hwnd) {
    for (auto& w : wins) {
      if (!w.owned) {
        out.hwnd = w.hwnd;
        break;
      }
    }
  }
  out.visible = out.hwnd != nullptr;

  // Owned windows are where the browser puts its own dialogs
  for (auto& w : wins) {
    if (!w.owned) continue;
    Elem el;
    if (FAILED(s.note(s.uia->ElementFromHandle(w.hwnd, el.GetAddressOf()))) || !el) continue;
    std::vector<ButtonRec> buttons;
    bool sawBrowserUi = false;
    collectButtons(s, {kDialogNodes, kDialogDepth}, el, buttons, &sawBrowserUi);
    if (sawBrowserUi || buttons.empty()) continue;
    out.dialogs.push_back(evaluateDialog(buttons));
  }
  if (Err e = sessionError(s); e != Err::None) return e;
  if (!out.hwnd || !needBrowserUi) return Err::None;

  if (FAILED(s.note(s.uia->ElementFromHandle(out.hwnd, out.window.GetAddressOf()))) || !out.window) {
    return sessionError(s) == Err::None ? Err::Failed : Err::Timeout;
  }

  Elem toolbarField;
  Elem idField;
  walk(s, fullBudget(), out.window, [&](const Elem& el, const std::string& role, int depth, const Path& path) {
    if (role == "AXWebArea") {
      auto id = autoIdOf(s, el.Get());
      if (id && *id == "commonDialogWindow") {
        std::vector<ButtonRec> buttons;
        collectButtons(s, {kDialogNodes, kDialogDepth}, el, buttons, nullptr);
        out.dialogs.push_back(evaluateDialog(buttons));
      } else if (!out.mainDoc) {
        auto url = valueOf(s, el.Get());
        if (url && isPageUrl(*url)) out.mainDoc = el;
      }
      return Visit::Skip;
    }
    // A window nested in the browser window is an in-window dialog
    if (role == "AXWindow" && depth > 0) {
      std::vector<ButtonRec> buttons;
      bool sawBrowserUi = false;
      collectButtons(s, {kDialogNodes, kDialogDepth}, el, buttons, &sawBrowserUi);
      if (!sawBrowserUi && !buttons.empty()) {
        out.dialogs.push_back(evaluateDialog(buttons));
        return Visit::Skip;
      }
    }
    if (role == "AXTextField" || role == "AXComboBox") {
      auto id = autoIdOf(s, el.Get());
      if (id && *id == "urlbar-input") {
        if (!idField) idField = el;
      } else if (role == "AXTextField" && !toolbarField) {
        if (std::find(path.begin(), path.end(), "AXToolbar") != path.end()) toolbarField = el;
      }
    }
    return Visit::Descend;
  });
  out.addressEl = idField ? idField : toolbarField;
  return sessionError(s);
}

std::vector<int> runtimeIdOf(IUIAutomationElement* el) {
  std::vector<int> out;
  SAFEARRAY* sa = nullptr;
  if (FAILED(el->GetRuntimeId(&sa)) || !sa) return out;
  LONG lb = 0, ub = -1;
  SafeArrayGetLBound(sa, 1, &lb);
  SafeArrayGetUBound(sa, 1, &ub);
  int* data = nullptr;
  if (SUCCEEDED(SafeArrayAccessData(sa, reinterpret_cast<void**>(&data)))) {
    for (LONG i = 0; i <= ub - lb; i++) out.push_back(data[i]);
    SafeArrayUnaccessData(sa);
  }
  SafeArrayDestroy(sa);
  return out;
}

struct GenState {
  std::vector<int> last;
  int gen = 0;
};

// A new document element gets a new RuntimeId. The counter survives between calls.
int generationFor(int pid, IUIAutomationElement* doc) {
  static std::mutex mu;
  static auto* states = new std::map<int, GenState>();
  std::vector<int> id = runtimeIdOf(doc);
  std::lock_guard<std::mutex> lock(mu);
  GenState& s = (*states)[pid];
  if (s.last.empty() || s.last != id) {
    s.last = id;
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

// A prefix tolerates names that carry trailing state. Name or placeholder may
// match, since a box can have both and pages differ on which one is the label.
bool labelMatches(Session& s, IUIAutomationElement* el, const Query& q) {
  std::string want = trim(q.label);
  auto fits = [&](const std::optional<std::string>& text) {
    if (!text) return false;
    std::string have = trim(*text);
    return q.labelPrefix ? startsWith(have, want) : have == want;
  };
  return fits(nameOf(s, el)) || fits(helpTextOf(s, el));
}

bool isIdQuery(const Query& q) { return q.kind == Query::Kind::Id || q.kind == Query::Kind::IdPrefix; }

bool idMatches(const Query& q, const std::string& id) {
  if (id.empty()) return false;
  return q.kind == Query::Kind::Id ? id == q.id : startsWith(id, q.id);
}

bool matches(Session& s, const Query& q, IUIAutomationElement* el, const std::string& role) {
  if (q.kind == Query::Kind::RoleLabel) {
    if (!roleMatches(q.role, role)) return false;
    return labelMatches(s, el, q);
  }
  return idMatches(q, autoIdOf(s, el).value_or(""));
}

struct Match {
  Elem el;
  ElementInfo info;
};

// A search over a large page can outlast the short provider timeout openSession sets
class LongTransaction {
 public:
  LongTransaction(Session& s, DWORD ms) {
#ifdef __IUIAutomation2_INTERFACE_DEFINED__
    if (SUCCEEDED(s.uia.As(&uia2_)) && SUCCEEDED(uia2_->get_TransactionTimeout(&saved_))) {
      uia2_->put_TransactionTimeout(ms);
    } else {
      uia2_.Reset();
    }
#else
    (void)s;
    (void)ms;
#endif
  }
  LongTransaction(const LongTransaction&) = delete;
  LongTransaction& operator=(const LongTransaction&) = delete;
  ~LongTransaction() {
#ifdef __IUIAutomation2_INTERFACE_DEFINED__
    if (uia2_) uia2_->put_TransactionTimeout(saved_);
#endif
  }

 private:
#ifdef __IUIAutomation2_INTERFACE_DEFINED__
  ComPtr<IUIAutomation2> uia2_;
  DWORD saved_ = 0;
#endif
};

// A prefix search needs substring matching, which needs IUIAutomation6 (Windows 10 1809); without it the condition
// is null and the caller walks instead. The substring only narrows the search; idMatches still decides.
ComPtr<IUIAutomationCondition> idCondition(Session& s, const Query& q) {
  Bstr want(q.id);
  VARIANT v;
  VariantInit(&v);
  v.vt = VT_BSTR;
  v.bstrVal = want.get();
  ComPtr<IUIAutomationCondition> cond;
  if (q.kind == Query::Kind::Id) {
    s.note(s.uia->CreatePropertyCondition(UIA_AutomationIdPropertyId, v, cond.GetAddressOf()));
    return cond;
  }
#ifdef __IUIAutomation6_INTERFACE_DEFINED__
  ComPtr<IUIAutomation6> uia6;
  if (SUCCEEDED(s.uia.As(&uia6))) {
    s.note(s.uia->CreatePropertyConditionEx(UIA_AutomationIdPropertyId, v,
                                            static_cast<PropertyConditionFlags>(kMatchSubstring), cond.GetAddressOf()));
  }
#endif
  return cond;
}

// Chrome leaves generic divs out of the control view even when they carry an HTML id, which it reports as the
// AutomationId; the raw view keeps them. Returns false when the search did not run; the caller walks unless that
// was a timeout.
bool findInRawView(Session& s, const Elem& doc, const Query& q, size_t limit, std::vector<Match>& out) {
  // The walk never matched an empty id, and an empty prefix matches every id, which is left to the walk
  if (q.id.empty()) return q.kind == Query::Kind::Id;
  ULONGLONG now = GetTickCount64();
  ULONGLONG left = s.deadline > now ? s.deadline - now : 0;
  // A search with less time than this would run past the deadline before its hits were described
  if (left < kMinIdSearchMs + kDescribeReserveMs) {
    s.timedOut = true;
    return false;
  }
  DWORD searchMs = static_cast<DWORD>(std::min<ULONGLONG>(kIdSearchTimeoutMs, left - kDescribeReserveMs));
  ComPtr<IUIAutomationCondition> raw;
  ComPtr<IUIAutomationCacheRequest> cr;
  if (FAILED(s.note(s.uia->get_RawViewCondition(raw.GetAddressOf()))) || !raw) return false;
  if (FAILED(s.note(s.uia->CreateCacheRequest(cr.GetAddressOf()))) || !cr) return false;
  if (FAILED(s.note(cr->put_TreeFilter(raw.Get()))) || FAILED(s.note(cr->put_TreeScope(TreeScope_Element))) ||
      FAILED(s.note(cr->AddProperty(UIA_AutomationIdPropertyId)))) {
    return false;
  }
  ComPtr<IUIAutomationCondition> cond = idCondition(s, q);
  if (!cond) return false;
  ComPtr<IUIAutomationElementArray> found;
  HRESULT hr;
  {
    LongTransaction longer(s, searchMs);
    hr = s.note(doc->FindAllBuildCache(TreeScope_Subtree, cond.Get(), cr.Get(), found.GetAddressOf()));
  }
  if (FAILED(hr)) return false;
  // No matches comes back as a null array
  if (!found) return true;
  int n = 0;
  if (FAILED(s.note(found->get_Length(&n)))) return false;
  // No deadline check here: the search succeeded, and dropping its hits would turn a find into a timeout
  for (int i = 0; i < n && out.size() < limit; i++) {
    Elem el;
    if (FAILED(s.note(found->GetElement(i, el.GetAddressOf()))) || !el) {
      s.walkBroken = true;
      continue;
    }
    Bstr cached;
    std::string id = SUCCEEDED(s.note(el->get_CachedAutomationId(cached.put())))
                         ? cached.utf8()
                         : autoIdOf(s, el.Get()).value_or("");
    if (!idMatches(q, id)) continue;
    out.push_back({el, describe(s, el.Get(), roleOf(s, el.Get()), kLabelMax)});
  }
  return true;
}

// One pre-order pass over the control view: keeps the last nth candidates, snapshots the nth-nearest when the
// anchor shows up, and keeps walking only to catch a second anchor
Err findAnchored(Session& s, const Primary& p, const Query& q, std::vector<Match>& out) {
  std::deque<Elem> recent;
  Elem picked;
  int anchors = 0;
  if (p.mainDoc) {
    walk(s, fullBudget(), p.mainDoc, [&](const Elem& el, const std::string& role, int, const Path&) {
      auto id = autoIdOf(s, el.Get());
      if (id && *id == q.anchorId) {
        if (++anchors > 1) return Visit::Stop;
        if (recent.size() == static_cast<size_t>(q.nth)) picked = recent.front();
        return Visit::Descend;
      }
      if (anchors == 0 && roleMatches(q.role, role)) {
        if (q.hasLabel && !labelMatches(s, el.Get(), q)) return Visit::Descend;
        recent.push_back(el);
        if (recent.size() > static_cast<size_t>(q.nth)) recent.pop_front();
      }
      return Visit::Descend;
    });
  }
  if (Err e = sessionError(s); e != Err::None) return e;
  if (anchors == 0) return Err::NotFound;
  if (anchors > 1) return Err::Ambiguous;
  if (!picked) return Err::NotFound;
  out.push_back({picked, describe(s, picked.Get(), roleOf(s, picked.Get()), kLabelMax)});
  return sessionError(s);
}

Err findIn(Session& s, int pid, const Query& q, size_t limit, std::vector<Match>& out) {
  Primary p;
  if (Err e = scanApp(s, pid, p, true); e != Err::None) return e;
  if (!p.hwnd) return Err::NoWindow;
  if (q.kind == Query::Kind::Anchored) return findAnchored(s, p, q, out);
  // Dialog scans use small budgets of their own; only this walk running out counts
  s.incomplete = false;
  s.walkBroken = false;
  if (!p.mainDoc) return sessionError(s);
  if (isIdQuery(q) && (findInRawView(s, p.mainDoc, q, limit, out) || s.timedOut)) return sessionError(s);
  walk(s, fullBudget(), p.mainDoc, [&](const Elem& el, const std::string& role, int, const Path&) {
    if (matches(s, q, el.Get(), role)) {
      out.push_back({el, describe(s, el.Get(), role, kLabelMax)});
      if (out.size() >= limit) return Visit::Stop;
    }
    return Visit::Descend;
  });
  return sessionError(s);
}

bool focusedIs(Session& s, const Elem& el) {
  Elem f;
  if (FAILED(s.note(s.uia->GetFocusedElement(f.GetAddressOf()))) || !f) return false;
  return sameElement(s, f.Get(), el.Get());
}

// Common prologue: COM scope must outlive the session, so callers declare it first
Err begin(Session& s, int pid) {
  if (Err e = processAlive(pid); e != Err::None) return e;
  return openSession(s);
}

}  // namespace

bool isTrusted() { return true; }

Err observe(int pid, Observation& out) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;

  HWND fg = GetForegroundWindow();
  DWORD fgPid = 0;
  if (fg) GetWindowThreadProcessId(fg, &fgPid);
  out.frontmost = fgPid == static_cast<DWORD>(pid);

  Primary p;
  if (Err e = scanApp(s, pid, p, true); e != Err::None) return e;
  out.windowVisible = p.visible;
  if (const DialogHit* d = pickDialog(p.dialogs)) out.dialog = d->info;

  if (p.addressEl) {
    if (auto v = valueOf(s, p.addressEl.Get())) out.addressBarUrl = *v;
  }
  if (p.mainDoc) {
    Page page;
    page.url = valueOf(s, p.mainDoc.Get()).value_or("");
    page.title = nameOf(s, p.mainDoc.Get()).value_or("");
    // Both browsers surface the MSAA busy state through the legacy pattern
    bool busy = false;
    ComPtr<IUIAutomationLegacyIAccessiblePattern> legacy;
    if (SUCCEEDED(s.note(p.mainDoc->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId,
                                                         __uuidof(IUIAutomationLegacyIAccessiblePattern),
                                                         reinterpret_cast<void**>(legacy.GetAddressOf())))) &&
        legacy) {
      DWORD state = 0;
      if (SUCCEEDED(s.note(legacy->get_CurrentState(&state)))) busy = (state & STATE_SYSTEM_BUSY) != 0;
    }
    page.busy = busy;
    page.loaded = !busy;
    page.generation = generationFor(pid, p.mainDoc.Get());
    out.page = page;
  }

  Elem focused;
  if (SUCCEEDED(s.note(s.uia->GetFocusedElement(focused.GetAddressOf()))) && focused) {
    int fpid = 0;
    focused->get_CurrentProcessId(&fpid);
    if (fpid == pid) out.focused = describe(s, focused.Get(), roleOf(s, focused.Get()), kLabelMax);
  }
  return sessionError(s);
}

Err find(int pid, const Query& q, std::vector<ElementInfo>& out) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  std::vector<Match> found;
  if (Err e = findIn(s, pid, q, 200, found); e != Err::None) return e;
  for (auto& m : found) out.push_back(m.info);
  return Err::None;
}

Err focus(int pid, const Query& q, bool& focusedMatches) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  std::vector<Match> found;
  if (Err e = findIn(s, pid, q, 2, found); e != Err::None) return e;
  if (found.empty()) return Err::NotFound;
  if (found.size() > 1) return Err::Ambiguous;
  HRESULT hr = s.note(found[0].el->SetFocus());
  if (hr == kUiaTimeout) return Err::Timeout;
  if (FAILED(hr)) return Err::Failed;
  for (int i = 0; i < 10 && !focusedMatches; i++) {
    focusedMatches = focusedIs(s, found[0].el);
    if (!focusedMatches) std::this_thread::sleep_for(std::chrono::milliseconds(40));
  }
  return sessionError(s);
}

Err focusDocument(int pid, bool& focusedMatches) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  Primary p;
  if (Err e = scanApp(s, pid, p, true); e != Err::None) return e;
  if (!p.hwnd) return Err::NoWindow;
  if (!p.mainDoc) return Err::NotFound;
  HRESULT hr = s.note(p.mainDoc->SetFocus());
  if (hr == kUiaTimeout) return Err::Timeout;
  if (FAILED(hr)) return Err::Failed;
  for (int i = 0; i < 10 && !focusedMatches; i++) {
    Elem f;
    if (SUCCEEDED(s.note(s.uia->GetFocusedElement(f.GetAddressOf()))) && f) {
      // Focus may land on the document or on a descendant of it
      for (int up = 0; f && up < kMaxDepth && !focusedMatches; up++) {
        focusedMatches = sameElement(s, f.Get(), p.mainDoc.Get());
        Elem parent;
        s.note(s.walker->GetParentElement(f.Get(), parent.GetAddressOf()));
        f = parent;
      }
    }
    if (!focusedMatches) std::this_thread::sleep_for(std::chrono::milliseconds(40));
  }
  return sessionError(s);
}

Err readValue(int pid, const Query& q, std::optional<std::string>& value) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  std::vector<Match> found;
  if (Err e = findIn(s, pid, q, 2, found); e != Err::None) return e;
  if (found.empty()) return Err::NotFound;
  if (found.size() > 1) return Err::Ambiguous;
  // A password field never gives up its value
  if (!isPassword(s, found[0].el.Get())) value = valueOf(s, found[0].el.Get());
  return sessionError(s);
}

Err pressDialogButton(int pid, DialogButton which, bool& pressed) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  Primary p;
  if (Err e = scanApp(s, pid, p, true); e != Err::None) return e;
  const DialogHit* d = pickDialog(p.dialogs);
  // Only the browser's own leave dialog is ever pressed
  if (!d || d->info.kind != DialogKind::Leave) return Err::NotFound;
  const Elem& button = which == DialogButton::Leave ? d->leave : d->stay;
  if (!button) return Err::NotFound;
  ComPtr<IUIAutomationInvokePattern> invoke;
  HRESULT hr = s.note(button->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern),
                                                   reinterpret_cast<void**>(invoke.GetAddressOf())));
  if (hr == kUiaTimeout) return Err::Timeout;
  if (FAILED(hr) || !invoke) {
    pressed = false;
    return Err::None;
  }
  hr = s.note(invoke->Invoke());
  if (hr == kUiaTimeout) return Err::Timeout;
  pressed = SUCCEEDED(hr);
  return Err::None;
}

Err pressOption(int pid, const Query& q, bool& pressed) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  std::vector<Match> found;
  if (Err e = findIn(s, pid, q, 2, found); e != Err::None) return e;
  if (s.incomplete) return Err::Failed;
  // Treated like a list that moved, which callers may look for again; nothing was pressed
  if (s.walkBroken || found.empty()) return Err::NotFound;
  if (found.size() > 1) return Err::Ambiguous;
  ComPtr<IUIAutomationInvokePattern> invoke;
  HRESULT hr = s.note(found[0].el->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern),
                                                       reinterpret_cast<void**>(invoke.GetAddressOf())));
  if (hr == kUiaTimeout) return Err::Timeout;
  if (SUCCEEDED(hr) && invoke) {
    hr = s.note(invoke->Invoke());
    if (hr == kUiaTimeout) return Err::Timeout;
    pressed = SUCCEEDED(hr);
    return Err::None;
  }
  // A menu item that opens a submenu offers expand/collapse instead of Invoke
  ComPtr<IUIAutomationLegacyIAccessiblePattern> legacy;
  hr = s.note(found[0].el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId,
                                               __uuidof(IUIAutomationLegacyIAccessiblePattern),
                                               reinterpret_cast<void**>(legacy.GetAddressOf())));
  if (hr == kUiaTimeout) return Err::Timeout;
  if (FAILED(hr) || !legacy) {
    pressed = false;
    return Err::None;
  }
  hr = s.note(legacy->DoDefaultAction());
  if (hr == kUiaTimeout) return Err::Timeout;
  pressed = SUCCEEDED(hr);
  return Err::None;
}

Err inventory(int pid, std::vector<ElementInfo>& out) {
  ComScope com;
  Session s;
  if (Err e = begin(s, pid); e != Err::None) return e;
  Primary p;
  if (Err e = scanApp(s, pid, p, true); e != Err::None) return e;
  if (!p.hwnd) return Err::NoWindow;
  if (!p.mainDoc) return Err::NotFound;
  walk(s, fullBudget(), p.mainDoc, [&](const Elem& el, const std::string& role, int depth, const Path&) {
    if (!controlRoles().count(role) && !inventoryOnlyRoles().count(role)) return Visit::Descend;
    ElementInfo info = describe(s, el.Get(), role, kInventoryLabelMax);
    info.depth = depth;
    out.push_back(std::move(info));
    return Visit::Descend;
  });
  return sessionError(s);
}

// UIA needs no per-app switch; Chromium turns its tree on when a UIA client connects
Err setManualAccessibility(int pid, int& axError) {
  axError = 0;
  return processAlive(pid);
}

}  // namespace native
}  // namespace ax

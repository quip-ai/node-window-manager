// Platform-neutral types for the accessibility sensor. ax_binding.cc turns them
// into N-API promises; ax_macos.mm and ax_windows.cc fill them in.
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace ax {

// Stable strings that reach JS as Error.code. Never carry element text.
// Ambiguous: a focus or read query matched more than one element (HTML ids can repeat),
// or an anchored query's anchor did.
// Truncated: a walk hit the node or depth budget, so "none" or "exactly one" can't be proven.
// Busy: too many calls already waiting on the same pid.
// InvalidArgument: a malformed pid, query or button name.
enum class Err {
  None,
  NotTrusted,
  AppNotFound,
  NoWindow,
  Timeout,
  NotFound,
  Ambiguous,
  Truncated,
  Busy,
  InvalidArgument,
  Unsupported,
  Failed
};

inline const char* errCode(Err e) {
  switch (e) {
    case Err::NotTrusted: return "not_trusted";
    case Err::AppNotFound: return "app_not_found";
    case Err::NoWindow: return "no_window";
    case Err::Timeout: return "timeout";
    case Err::NotFound: return "not_found";
    case Err::Ambiguous: return "ambiguous";
    case Err::Truncated: return "truncated";
    case Err::Busy: return "busy";
    case Err::InvalidArgument: return "invalid_argument";
    case Err::Unsupported: return "unsupported";
    default: return "failed";
  }
}

// Anchored: the nth (1 = nearest) element matching role (and label, when hasLabel)
// that precedes the one element whose id is anchorId, in document order.
// labelPrefix: label holds a prefix instead of the whole label (RoleLabel, Anchored).
struct Query {
  enum class Kind { Id, IdPrefix, RoleLabel, Anchored };
  Kind kind = Kind::Id;
  std::string id;        // Id, IdPrefix
  std::string role;      // RoleLabel, Anchored
  std::string label;     // RoleLabel, Anchored when hasLabel
  bool hasLabel = false;  // Anchored
  bool labelPrefix = false;  // RoleLabel, Anchored
  std::string anchorId;  // Anchored
  int nth = 1;           // Anchored
};

struct ElementInfo {
  std::string role;
  std::optional<std::string> subrole;
  std::optional<std::string> id;
  std::optional<std::string> label;  // controls and buttons only
  bool enabled = true;
  bool focused = false;
  std::optional<int> valueLength;  // never the value itself
  int depth = 0;                   // set by inventory only
};

enum class DialogKind { None, Leave, Other };

struct Dialog {
  DialogKind kind = DialogKind::None;
  bool hasLeave = false;
  bool hasStay = false;
  int buttonCount = 0;  // Other only
};

struct Page {
  std::string url;
  std::string title;
  bool loaded = false;
  bool busy = false;
  int generation = 0;
};

// Partial when truncated: the walk hit its budget or the call ran out of time
struct Inventory {
  std::vector<ElementInfo> items;
  bool truncated = false;
};

struct Observation {
  bool frontmost = false;
  bool windowVisible = false;
  Dialog dialog;
  std::optional<std::string> addressBarUrl;
  std::optional<Page> page;
  std::optional<ElementInfo> focused;
  bool truncated = false;  // the browser-window scan hit its budget
};

enum class DialogButton { Leave, Stay };

// Implemented per platform. All run on a worker thread, never the JS thread.
namespace native {
bool isTrusted();
Err observe(int pid, Observation& out);
Err find(int pid, const Query& q, std::vector<ElementInfo>& out);
Err focus(int pid, const Query& q, bool& focusedMatches);
Err focusDocument(int pid, bool& focusedMatches);
// Resolves to nullopt when the element exists but has no string value.
Err readValue(int pid, const Query& q, std::optional<std::string>& value);
Err pressDialogButton(int pid, DialogButton which, bool& pressed);
Err inventory(int pid, Inventory& out);
Err setManualAccessibility(int pid, int& axError);
}  // namespace native

}  // namespace ax

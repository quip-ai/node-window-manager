// Browser accessibility sensor. Every call runs on a native worker thread and
// returns a promise. Rejections are Errors whose `code` is an AxErrorCode.
// Calls for one pid run one at a time in call order; a few may wait, more reject `busy`.

/**
 * - `timeout`: the browser stopped answering, or the call ran past its 5 s deadline
 *   (axInventory resolves its partial list instead; see AxInventory).
 * - `truncated`: a tree walk hit its node or depth budget before it could prove a
 *   find/focus/read result complete or unique.
 * - `busy`: too many calls already waiting on the same pid.
 * - `invalid_argument`: malformed pid (must be an integer from 1 to 2^31-1), query or button name.
 */
export type AxErrorCode =
  | "not_trusted"
  | "app_not_found"
  | "no_window"
  | "timeout"
  | "not_found"
  | "ambiguous"
  | "truncated"
  | "busy"
  | "invalid_argument"
  | "failed"
  | "unsupported";

export interface IAxElementInfo {
  /** macOS AX role name; on Windows the UIA control type mapped to the nearest AX name */
  role: string;
  subrole?: string;
  /** HTML id (AXDOMIdentifier / UIA AutomationId) */
  id?: string;
  /** Controls and buttons only, truncated; never links or static text */
  label?: string;
  enabled: boolean;
  focused: boolean;
  /** Length of the value, never the value; absent for password fields */
  valueLength?: number;
}

export interface IAxInventoryEntry extends IAxElementInfo {
  /** Nesting depth below the page's web area */
  depth: number;
}

/** Still a plain array. `truncated` is set when the walk hit its budget or the 15 s inventory deadline; the list is then partial. */
export type AxInventory = IAxInventoryEntry[] & { truncated?: boolean };

export type AxDialogState =
  | { kind: "none" }
  | { kind: "leave"; buttons: ("leave" | "stay")[] }
  | { kind: "other"; buttonCount: number };

export interface IAxPage {
  url: string;
  title: string;
  loaded: boolean;
  busy: boolean;
  /** Per-pid counter that increases when the page's document element is replaced */
  generation: number;
}

export interface IAxObservation {
  frontmost: boolean;
  windowVisible: boolean;
  dialog: AxDialogState;
  addressBarUrl: string | null;
  page: IAxPage | null;
  focused: IAxElementInfo | null;
  /** The browser-window scan hit its budget, so the page or dialog may have been missed */
  truncated?: boolean;
}

/**
 * - `{ id }` / `{ idPrefix }`: HTML id (prefix) match.
 * - `{ role, label }`: role plus control label (title, then description, then placeholder),
 *   compared trimmed and whole. `{ role, labelPrefix }`: the trimmed label starts with the
 *   trimmed prefix, for labels with trailing state (an open dropdown's options, a weekday).
 *   Blank labels and prefixes reject `invalid_argument`; `label` and `labelPrefix` can't be combined.
 * - Anchored `{ role, label? | labelPrefix?, before: { id }, nth }`: walking the main web area in
 *   document (pre-order) order, the nth element (1 = nearest) matching role (and label, if given) that
 *   precedes the one element whose id is `before.id`. Picks one of several identical elements
 *   by position, e.g. the unlabelled units field of a row: the 2nd AXTextField before that
 *   row's remove button.
 *   The anchor must match exactly one element: none rejects `not_found`, several reject
 *   `ambiguous`. Fewer than `nth` matches before the anchor rejects `not_found` (axFind
 *   included, so it never resolves []). Windows: UIA control-view order,
 *   label matches the UIA Name only.
 * - Keys from different shapes never combine (e.g. `id` with `role`, or `nth` without `before`):
 *   such a query, like any malformed one (nth not an integer >= 1, empty role or id), rejects
 *   `invalid_argument`.
 * - Windows reports a multi-line text field as `AXTextArea`, as macOS does.
 */
export type AxQuery =
  | AxIdQuery
  | AxIdPrefixQuery
  | AxRoleLabelQuery
  | AxRoleLabelPrefixQuery
  | AxAnchoredQuery
  | AxAnchoredPrefixQuery;

// The `?: never` members make mixed queries a type error
export interface AxIdQuery {
  id: string;
  idPrefix?: never;
  role?: never;
  label?: never;
  labelPrefix?: never;
  before?: never;
  nth?: never;
}

export interface AxIdPrefixQuery {
  idPrefix: string;
  id?: never;
  role?: never;
  label?: never;
  labelPrefix?: never;
  before?: never;
  nth?: never;
}

export interface AxRoleLabelQuery {
  role: string;
  label: string;
  labelPrefix?: never;
  id?: never;
  idPrefix?: never;
  before?: never;
  nth?: never;
}

export interface AxRoleLabelPrefixQuery {
  role: string;
  labelPrefix: string;
  label?: never;
  id?: never;
  idPrefix?: never;
  before?: never;
  nth?: never;
}

export interface AxAnchoredQuery {
  role: string;
  label?: string;
  labelPrefix?: never;
  before: { id: string };
  /** Integer >= 1; 1 is the nearest preceding match */
  nth: number;
  id?: never;
  idPrefix?: never;
}

export interface AxAnchoredPrefixQuery {
  role: string;
  labelPrefix: string;
  label?: never;
  before: { id: string };
  nth: number;
  id?: never;
  idPrefix?: never;
}

export interface IAxManualAccessibilityResult {
  ok: boolean;
  /** Raw AXError; 0 is success. Always 0 on Windows. */
  axError: number;
}

export interface IAx {
  axIsTrusted(): Promise<boolean>;
  axObserve(pid: number): Promise<IAxObservation>;
  /** Every match in document order, so duplicate ids are visible; [] when none. An anchored query resolves at most one element and rejects instead of resolving [] (see AxQuery). */
  axFind(pid: number, query: AxQuery): Promise<IAxElementInfo[]>;
  /** Resolves true when the focused element is then the queried one. Rejects `ambiguous` if the query matches several elements. */
  axFocus(pid: number, query: AxQuery): Promise<boolean>;
  axFocusDocument(pid: number): Promise<boolean>;
  /** The only call that returns a field value; null when the element has none or is a password field. Rejects `ambiguous` like axFocus. */
  axReadValue(pid: number, query: AxQuery): Promise<string | null>;
  /**
   * Presses the browser's own leave dialog on the observed window; never a page-modal alert or confirm.
   * Rejects `ambiguous` when a dialog window sits over the observed window and another browser window
   * at once (macOS), since it can't be tied to either; observe reports no dialog then.
   */
  axPressDialogButton(pid: number, which: "leave" | "stay"): Promise<boolean>;
  axInventory(pid: number): Promise<AxInventory>;
  axSetManualAccessibility(pid: number): Promise<IAxManualAccessibilityResult>;
}

const AX_METHODS: (keyof IAx)[] = [
  "axIsTrusted",
  "axObserve",
  "axFind",
  "axFocus",
  "axFocusDocument",
  "axReadValue",
  "axPressDialogButton",
  "axInventory",
  "axSetManualAccessibility"
];

export function createAx(addon: any): IAx {
  const out: any = {};
  for (const name of AX_METHODS) {
    out[name] =
      addon && typeof addon[name] === "function"
        ? (...args: any[]) => addon[name](...args)
        : () => {
            const err: any = new Error("unsupported");
            err.code = "unsupported";
            return Promise.reject(err);
          };
  }
  return out as IAx;
}

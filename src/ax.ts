// Browser accessibility sensor. Every call runs on a native worker thread and
// returns a promise. Rejections are Errors whose `code` is an AxErrorCode.

export type AxErrorCode =
  | "not_trusted"
  | "app_not_found"
  | "no_window"
  | "timeout"
  | "not_found"
  | "ambiguous"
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
  /** Length of the value, never the value */
  valueLength?: number;
}

export interface IAxInventoryEntry extends IAxElementInfo {
  /** Nesting depth below the page's web area */
  depth: number;
}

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
}

export type AxQuery =
  | { id: string }
  | { idPrefix: string }
  | { role: string; label: string };

export interface IAxManualAccessibilityResult {
  ok: boolean;
  /** Raw AXError; 0 is success. Always 0 on Windows. */
  axError: number;
}

export interface IAx {
  axIsTrusted(): Promise<boolean>;
  axObserve(pid: number): Promise<IAxObservation>;
  /** Every match in document order, so duplicate ids are visible; [] when none */
  axFind(pid: number, query: AxQuery): Promise<IAxElementInfo[]>;
  /** Resolves true when the focused element is then the queried one. Rejects `ambiguous` if the query matches several elements. */
  axFocus(pid: number, query: AxQuery): Promise<boolean>;
  axFocusDocument(pid: number): Promise<boolean>;
  /** The only call that returns a field value; null when the element has none. Rejects `ambiguous` like axFocus. */
  axReadValue(pid: number, query: AxQuery): Promise<string | null>;
  /** Presses the browser's own leave dialog; never a page-modal alert or confirm */
  axPressDialogButton(pid: number, which: "leave" | "stay"): Promise<boolean>;
  axInventory(pid: number): Promise<IAxInventoryEntry[]>;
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

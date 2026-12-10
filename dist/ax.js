"use strict";
// Browser accessibility sensor. Every call runs on a native worker thread and
// returns a promise. Rejections are Errors whose `code` is an AxErrorCode.
// Calls for one pid run one at a time in call order; a few may wait, more reject `busy`.
Object.defineProperty(exports, "__esModule", { value: true });
const AX_METHODS = [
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
function createAx(addon) {
    const out = {};
    for (const name of AX_METHODS) {
        out[name] =
            addon && typeof addon[name] === "function"
                ? (...args) => addon[name](...args)
                : () => {
                    const err = new Error("unsupported");
                    err.code = "unsupported";
                    return Promise.reject(err);
                };
    }
    return out;
}
exports.createAx = createAx;
//# sourceMappingURL=ax.js.map
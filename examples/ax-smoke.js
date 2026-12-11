// Exercises every ax* call against the spike test page only.
// Usage: node examples/ax-smoke.js <chrome|firefox> [pid] [--dialog]
//   Serve the spike folder (python3 server.py, port 8765), open
//   http://127.0.0.1:8765/test.html in its own browser window and bring that
//   window to the front yourself. The script never activates apps or sends input.
//   Nothing is printed unless the focused window is the test page.
//   --dialog: afterwards waits for you to type in the form and click
//   "Navigate away (script)"; it then presses Stay, and again Leave, on the dialog.
const { execFileSync } = require("child_process");
const { ax } = require("../dist/index");

const PROCESS_NAMES = { chrome: "Google Chrome", firefox: "firefox" };
const MARKER = "AX spike";

const which = process.argv[2];
if (!PROCESS_NAMES[which]) {
  console.error("usage: node examples/ax-smoke.js <chrome|firefox> [pid] [--dialog]");
  process.exit(2);
}
const withDialog = process.argv.includes("--dialog");
const given = process.argv[3] && /^\d+$/.test(process.argv[3]) ? process.argv[3] : null;
const pid = Number(given || execFileSync("pgrep", ["-x", PROCESS_NAMES[which]]).toString().split("\n")[0]);

const sleep = ms => new Promise(r => setTimeout(r, ms));
const time = async (label, p) => {
  const t = Date.now();
  try {
    const r = await p;
    console.log(`${label} (${Date.now() - t} ms)`, JSON.stringify(r));
    return r;
  } catch (e) {
    console.log(`${label} (${Date.now() - t} ms) REJECTED code=${e.code}`);
    return undefined;
  }
};

async function waitFor(label, pred, seconds) {
  for (let i = 0; i < seconds * 4; i++) {
    let o;
    try {
      o = await ax.axObserve(pid);
    } catch (e) {
      console.log(`${label}: axObserve rejected code=${e.code}, still polling`);
      await sleep(250);
      continue;
    }
    if (pred(o)) {
      console.log(`${label}:`, JSON.stringify({ dialog: o.dialog, page: o.page, addr: o.addressBarUrl }));
      return o;
    }
    await sleep(250);
  }
  console.log(`${label}: timed out`);
  return null;
}

(async () => {
  console.log(`${which} pid=${pid}`);
  console.log("trusted", await ax.axIsTrusted());
  console.log("setManualAccessibility", JSON.stringify(await ax.axSetManualAccessibility(pid).catch(e => e.code)));

  const first = await ax.axObserve(pid).catch(e => ({ error: e.code }));
  if (!first.page || !first.page.title.includes(MARKER)) {
    console.log("focused window is not the AX spike test page; stopping without reading more", first.error || "");
    process.exit(1);
  }
  console.log("observe#1", JSON.stringify(first));
  const second = await time("observe#2", ax.axObserve(pid));
  console.log("generation stable:", first.page.generation === second.page.generation);

  await time("find #billingType", ax.axFind(pid, { id: "billingType" }));
  await time("find idPrefix service", ax.axFind(pid, { idPrefix: "service" }));
  await time("find role+label", ax.axFind(pid, { role: "AXTextField", label: "Service Code" }));
  await time("find missing", ax.axFind(pid, { id: "nope" }));
  // The test page has no duplicate ids; an idPrefix hitting two fields must be refused by focus/read
  await time("focus ambiguous idPrefix", ax.axFocus(pid, { idPrefix: "service" }));
  await time("readValue ambiguous idPrefix", ax.axReadValue(pid, { idPrefix: "service" }));

  await time("focus #billingType", ax.axFocus(pid, { id: "billingType" }));
  console.log("focused after focus:", JSON.stringify((await ax.axObserve(pid)).focused));
  await time("focus role+label", ax.axFocus(pid, { role: "AXTextField", label: "Units" }));
  await time("focus missing", ax.axFocus(pid, { id: "nope" }));
  await time("focusDocument", ax.axFocusDocument(pid));
  console.log("focused after focusDocument:", JSON.stringify((await ax.axObserve(pid)).focused));

  await time("readValue #units", ax.axReadValue(pid, { id: "units" }));
  await time("readValue #serviceCode", ax.axReadValue(pid, { id: "serviceCode" }));
  await time("readValue missing", ax.axReadValue(pid, { id: "nope" }));

  const inv = await ax.axInventory(pid);
  console.log(`inventory: ${inv.length} entries`);
  for (const e of inv) console.log("  " + " ".repeat(Math.min(e.depth, 20)) + JSON.stringify(e));

  await time("pressDialogButton with no dialog", ax.axPressDialogButton(pid, "stay"));
  await time("observe unknown pid", ax.axObserve(2147483000));

  if (withDialog) {
    console.log("Now type in any field, then click 'Navigate away (script)' (waiting 60 s for the dialog)");
    for (const answer of ["stay", "leave"]) {
      const shown = await waitFor("dialog shown", o => o.dialog.kind !== "none", 60);
      if (!shown) break;
      await time(`press ${answer}`, ax.axPressDialogButton(pid, answer));
      await waitFor(`after ${answer}`, o => o.dialog.kind === "none", 10);
      if (answer === "stay") console.log("Click 'Navigate away (script)' again (waiting 60 s)");
    }
    await waitFor("arrived", o => o.page && o.page.loaded && !o.page.busy && o.page.url.includes("next=2"), 20);
  }
})();

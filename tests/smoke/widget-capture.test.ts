import { describe, it, expect, beforeAll, afterAll } from "vitest";
import * as fs from "node:fs";
import { getBridge, disconnectBridge, callBridge, TEST_PREFIX } from "../setup.js";
import type { EditorBridge } from "../../src/bridge.js";

/*
 * capture_widget renders a WidgetBlueprint off-screen into its own render
 * target instead of reading a window back buffer, which is what
 * capture_screenshot target=window does and what has taken an editor down on
 * the RHI pixel-format assert. These cases pin the contract that matters: a
 * real PNG lands on disk at the size the caller asked for, and a non-widget
 * asset gets an error rather than a crash.
 */

let bridge: EditorBridge;
const ASSET = `${TEST_PREFIX}/WBP_CaptureSmoke`;

beforeAll(async () => {
  bridge = await getBridge();
  await callBridge(bridge, "create_widget_blueprint", {
    name: "WBP_CaptureSmoke",
    packagePath: TEST_PREFIX,
  });
  await callBridge(bridge, "add_widget", {
    assetPath: ASSET,
    widgetClass: "Overlay",
    widgetName: "RootOverlay",
  });
  await callBridge(bridge, "add_widget", {
    assetPath: ASSET,
    widgetClass: "TextBlock",
    widgetName: "Txt_Capture",
    parentWidgetName: "RootOverlay",
  });
});

afterAll(async () => {
  await callBridge(bridge, "delete_asset", { assetPath: ASSET });
  disconnectBridge();
});

describe("widget - capture", () => {
  it("capture_widget writes a PNG at the requested size", async () => {
    const r = await callBridge(bridge, "capture_widget", {
      assetPath: ASSET,
      filename: "WBP_CaptureSmoke_explicit.png",
      width: 320,
      height: 200,
    });
    expect(r.ok, r.error).toBe(true);
    const res = r.result as Record<string, unknown>;
    expect(res.width).toBe(320);
    expect(res.height).toBe(200);
    expect(res.sizeSource).toBe("explicit");

    const file = res.filename as string;
    expect(fs.existsSync(file), `expected ${file} on disk`).toBe(true);
    const bytes = fs.readFileSync(file);
    expect(bytes.length).toBeGreaterThan(0);
    // PNG magic: a truncated or half-written file would still exist.
    expect(bytes.subarray(0, 4).toString("hex")).toBe("89504e47");
  });

  it("capture_widget sizes itself from the widget when width/height are omitted", async () => {
    const r = await callBridge(bridge, "capture_widget", {
      assetPath: ASSET,
      filename: "WBP_CaptureSmoke_desired.png",
    });
    expect(r.ok, r.error).toBe(true);
    const res = r.result as Record<string, unknown>;
    expect(["desired", "fallback"]).toContain(res.sizeSource);
    expect(res.width as number).toBeGreaterThan(0);
    expect(res.height as number).toBeGreaterThan(0);
  });

  it("capture_widget rejects width without height", async () => {
    const r = await callBridge(bridge, "capture_widget", {
      assetPath: ASSET,
      width: 320,
    });
    expect(r.ok).toBe(false);
  });

  it("capture_widget rejects an asset that is not a WidgetBlueprint", async () => {
    const r = await callBridge(bridge, "capture_widget", {
      assetPath: "/Engine/BasicShapes/Cube",
    });
    expect(r.ok).toBe(false);
  });
});

describe("editor - window capture is opt-in", () => {
  it("capture_screenshot target=window is refused without allowWindowCapture", async () => {
    const r = await callBridge(bridge, "capture_screenshot", {
      filename: "window_guard.png",
      target: "window",
    });
    expect(r.ok).toBe(false);
    expect(String(r.error)).toMatch(/allowWindowCapture|widget\(capture\)/);
  });
});

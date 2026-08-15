/**
 * The workaround log is partitioned per editor (#817, plan item 6.4).
 *
 * The load-bearing property: a session's execute_python workaround history
 * (read by project(execute_python_report), #704) must not leak into or
 * truncate another session's log.
 */
import { afterEach, beforeEach, describe, expect, it } from "vitest";
import {
  pushWorkaround,
  getWorkarounds,
  clearWorkarounds,
  workaroundCount,
  resetAllWorkarounds,
} from "../../src/workaround-tracker.js";

beforeEach(() => {
  resetAllWorkarounds();
});

afterEach(() => {
  resetAllWorkarounds();
});

describe("workaround tracker partitioning", () => {
  it("keeps each session's entries to itself", () => {
    const a = { session: { key: "c:/proj/alpha" } };
    const b = { session: { key: "c:/proj/beta" } };

    pushWorkaround({ code: "alpha_only()", timestamp: "t1" }, a);
    pushWorkaround({ code: "beta_only()", timestamp: "t2" }, b);
    pushWorkaround({ code: "beta_again()", timestamp: "t3" }, b);

    expect(workaroundCount(a)).toBe(1);
    expect(workaroundCount(b)).toBe(2);
    expect(getWorkarounds(a).map((w) => w.code)).toEqual(["alpha_only()"]);
  });

  it("clears only the session that submitted", () => {
    const a = { session: { key: "c:/proj/alpha" } };
    const b = { session: { key: "c:/proj/beta" } };
    pushWorkaround({ code: "alpha_only()", timestamp: "t1" }, a);
    pushWorkaround({ code: "beta_only()", timestamp: "t2" }, b);

    clearWorkarounds(a);

    expect(workaroundCount(a)).toBe(0);
    expect(workaroundCount(b)).toBe(1);
  });

  it("routes a context with no session to the same partition as a bare call", () => {
    pushWorkaround({ code: "bare()", timestamp: "t1" });
    expect(workaroundCount({})).toBe(1);
    expect(getWorkarounds().map((w) => w.code)).toEqual(["bare()"]);
  });
});

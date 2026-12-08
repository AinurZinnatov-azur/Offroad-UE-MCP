import { describe, it, expect } from "vitest";
import { suggestNames } from "../../src/suggest.js";

describe("suggestNames", () => {
  it("returns the closest match for a transposition typo", () => {
    expect(suggestNames("matrial", ["material", "asset"])).toEqual(["material"]);
  });

  it("matches case-insensitively", () => {
    expect(suggestNames("Create", ["create", "delete"])).toEqual(["create"]);
  });

  it("ranks case-insensitive exact matches ahead of prefix matches", () => {
    // "create_asset" only prefix-matches; the exact (any case) wins.
    expect(suggestNames("create", ["create_asset", "Create"])).toEqual(["Create", "create_asset"]);
  });

  it("ranks prefix matches before substring matches", () => {
    // "place" is a prefix of place_actor and a substring of reposition_actor.
    expect(suggestNames("place", ["reposition_actor", "place_actor"])).toEqual(["place_actor"]);
  });

  it("accepts candidates within Levenshtein distance 3", () => {
    // distance 3 from "connect_to_proprty"; anything else is farther.
    expect(suggestNames("connect_to_proprty", ["connect_to_property", "disconnect_property"])).toEqual([
      "connect_to_property",
    ]);
  });

  it("returns nothing when every candidate is farther than distance 3", () => {
    expect(suggestNames("zzzzzzzz", ["material", "asset"])).toEqual([]);
  });

  it("returns an empty array for empty input or candidates", () => {
    expect(suggestNames("", ["material"])).toEqual([]);
    expect(suggestNames("material", [])).toEqual([]);
  });

  it("honours the limit", () => {
    const out = suggestNames("actor", ["place_actor", "delete_actor", "get_actor", "spawn_actor"], 2);
    expect(out.length).toBe(2);
  });

  it("keeps a deterministic order for equally close candidates", () => {
    expect(suggestNames("abcxyz", ["abcxyy", "abcxzz"])).toEqual(["abcxyy", "abcxzz"]);
  });
});
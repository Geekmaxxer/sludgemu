import { describe, expect, it } from "vitest";
import { validateProfile } from "./args";
import { DEFAULT_PROFILE } from "./types";
import type { Profile } from "./types";

function patched(patch: Partial<Profile>): Profile {
  return { ...DEFAULT_PROFILE, ...patch };
}

describe("validateProfile", () => {
  it("accepts the default profile", () => {
    expect(validateProfile(DEFAULT_PROFILE)).toBeNull();
  });

  it("rejects unknown enums, bad ranges and control characters", () => {
    expect(validateProfile(patched({ model: "series-z" as Profile["model"] }))).not.toBeNull();
    expect(validateProfile(patched({ overlay: "yes" as Profile["overlay"] }))).not.toBeNull();
    expect(validateProfile(patched({ frameDumpAt: -1 }))).not.toBeNull();
    expect(validateProfile(patched({ frameDumpAt: 90000 }))).not.toBeNull();
    expect(validateProfile(patched({ watchWrite: "bad\u0007" }))).not.toBeNull();
    expect(validateProfile(patched({ watchWrite: "x".repeat(128) }))).not.toBeNull();
  });
});

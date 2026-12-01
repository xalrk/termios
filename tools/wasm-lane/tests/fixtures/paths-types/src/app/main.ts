import { readFile } from "node:fs/promises";
import { createHash } from "node:crypto";
import fakelib = require("fakelib");
import { parse } from "typed-pkg";
import { linkedValue } from "linked";
import { formatBytes } from "@shared/format.js";

export async function digest(path: string): Promise<string> {
  const data = await readFile(path);
  await fakelib({ retries: "3" });
  const parsed = parse(globalThis.FAKELIB_VERSION);
  const n: 41 = linkedValue;
  return createHash("sha256").update(data).digest("hex") + formatBytes(data.length) + parsed.value + n;
}

process.stdout.write(Buffer.from("ok").toString("base64url"));

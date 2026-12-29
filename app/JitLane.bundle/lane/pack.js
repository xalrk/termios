// The lane's binary container, "TLP1": the 4 bytes "TLP1", a little-endian
// 32-bit header length, a UTF-8 JSON header, then the blob region. The
// header's "blobs" array lists {h: sha256 hex, o: offset, n: length} with
// offsets counted from the start of the blob region. Requests, responses and
// file sets fetched by the page all use it.
(function (root) {
  'use strict';
  const MAGIC = [0x54, 0x4c, 0x50, 0x31];

  function decodePack(buffer) {
    const bytes = buffer instanceof Uint8Array ? buffer : new Uint8Array(buffer);
    for (let i = 0; i < 4; i++)
      if (bytes[i] !== MAGIC[i]) throw new Error('not a TLP1 pack');
    const length = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength).getUint32(4, true);
    if (8 + length > bytes.length) throw new Error('truncated TLP1 header');
    const header = JSON.parse(new TextDecoder().decode(bytes.subarray(8, 8 + length)));
    const region = bytes.subarray(8 + length);
    const blobs = new Map();
    for (const blob of header.blobs || []) {
      if (blob.o < 0 || blob.n < 0 || blob.o + blob.n > region.length) throw new Error('blob outside the pack');
      blobs.set(blob.h, region.subarray(blob.o, blob.o + blob.n));
    }
    return { header, blobs };
  }

  // blobs: Map of hash -> Uint8Array.
  function encodePack(header, blobs) {
    const list = [];
    let offset = 0;
    for (const [h, bytes] of blobs) {
      list.push({ h, o: offset, n: bytes.length });
      offset += bytes.length;
    }
    const json = new TextEncoder().encode(JSON.stringify(Object.assign({}, header, { blobs: list })));
    const out = new Uint8Array(8 + json.length + offset);
    out.set(MAGIC, 0);
    new DataView(out.buffer).setUint32(4, json.length, true);
    out.set(json, 8);
    let at = 8 + json.length;
    for (const bytes of blobs.values()) {
      out.set(bytes, at);
      at += bytes.length;
    }
    return out;
  }

  root.LanePack = { decodePack, encodePack };
  if (typeof module !== 'undefined' && module.exports) module.exports = root.LanePack;
})(typeof self !== 'undefined' ? self : globalThis);

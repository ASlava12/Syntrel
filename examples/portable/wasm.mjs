import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";

async function load(path) {
    const { instance } = await WebAssembly.instantiate(await readFile(path), {});
    const { memory, syntrel_entry, __heap_base } = instance.exports;
    // These standalone modules have no allocator. Reserve a private region
    // above their stack and static data, then create the view after growth.
    const base = __heap_base.value;
    if (base + 24 > memory.buffer.byteLength) memory.grow(1);
    const data = new DataView(memory.buffer, base, 24);
    function call(inputSize, outputSize, steps = 100n, depth = 10n) {
        data.setUint32(20, 0xffffffff, true);
        return syntrel_entry(base + 1, inputSize, base + 11, outputSize,
                             steps, depth, base + 20);
    }
    return { data, call };
}

const { data, call } = await load(process.argv[2]);
data.setInt32(1, 20, true);
data.setInt32(5, 22, true);
assert.equal(call(8n, 4n), 0);
assert.equal(data.getUint32(20, true), 0);
assert.equal(data.getInt32(11, true), 42);

data.setInt32(1, 0x7fffffff, true);
assert.equal(call(8n, 4n), 1);
assert.ok(data.getUint32(20, true) > 0);
assert.equal(data.getInt32(11, true), 42);
data.setInt32(1, -30, true);
assert.equal(call(8n, 4n, 0n), 2);
assert.equal(call(8n, 4n, 100n, 0n), 3);
assert.equal(call(7n, 4n), 4);
assert.equal(call(8n, 3n), 4);
// High bits of an i64 length must not disappear on wasm32.
assert.equal(call(0x100000008n, 4n), 4);
assert.equal(call(8n, 0x100000004n), 4);
assert.equal(data.getInt32(11, true), 42);
assert.equal(call(8n, 4n), 0);
assert.equal(data.getInt32(11, true), -8);
console.log("42, checked overflow, limits and lengths");

if (process.argv[3]) {
    const h2 = await load(process.argv[3]);
    // DATA, HEADERS and CONTINUATION with every possible flag byte.
    for (const kind of [0, 1, 9]) {
        for (let flags = 0; flags < 256; flags++) {
            h2.data.setUint8(1, kind);
            h2.data.setUint8(2, flags);
            assert.equal(h2.call(2n, 8n), 0);
            const padded = (flags & 8) !== 0;
            const priority = (flags & 32) !== 0;
            const expected = kind === 9 ? 0 : Number(padded) + (kind === 1 && priority ? 5 : 0);
            assert.equal(h2.data.getBigUint64(11, true), BigInt(expected));
        }
    }
    console.log("Edge HTTP/2 overhead, 768 cases");
}

// Run with node test/host/test_activity.mjs. No browser or board required.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import vm from 'node:vm';

const page = readFileSync(new URL('../../main/gateway/activity.html', import.meta.url), 'utf8');
const elements = new Map([...page.matchAll(/id="(\w+)"/g)].map(([, id]) => [
    id, {dataset: {}, setAttribute(k, v) {this[k] = v;}}
]));
const get = id => elements.get(id);
let retry, online = false, uptime = 3601;
const ctx = vm.createContext({
    document: {getElementById: get},
    AbortController,
    setTimeout(fn, delay) { if (delay === 2000) retry = fn; },
    clearTimeout() {},
    async fetch(url) {
        assert.equal(url, '/live.json');
        return {ok: online, async json() {
            return {local: 'active', runs: 7, stage: 'Calling model', turns: 3, calls: 4, tools: 1,
                    internal: 1024, psram: 2097152, uptime};
        }};
    }
});
await vm.runInContext(page.match(/<script>([\s\S]+)<\/script>/)[1], ctx);
assert.equal(get('stage').textContent, 'No connection');
online = true;
await retry();
assert.equal(get('stage').textContent, 'Calling model');
assert.equal(get('psram').textContent, '2.00 MiB');
assert.equal(get('internal').textContent, '1.0 KiB');
assert.equal(get('uptime').textContent, 'Up 1h 0m 1s');
assert.equal(get('calls').textContent, 4);
assert.equal(get('local').textContent, 'active · 7 completed');
for (let i = 0; i < 80; ++i) { uptime++; await retry(); }
assert.equal(get('plot').points.split(' ').length, 60);
uptime = 1;
await retry();
assert.equal(get('plot').points.split(' ').length, 1);
console.log('Activity dashboard polling, recovery, rendering and history bounds: PASS');

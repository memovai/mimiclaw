import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import vm from 'node:vm';
import { setImmediate } from 'node:timers/promises';

const source = readFileSync(new URL('../../main/onboard/onboard_html.h', import.meta.url), 'utf8');
const script = source.split('"</div><script>"')[1].split('"</script>"')[0]
  .trim().split('\n').filter(Boolean).map(line => JSON.parse(line)).join('');
const fields = {};
const element = () => ({
  value: '', style: {}, after() {}, append(child) { fields[child.id] = child; },
});
const field = id => fields[id] ??= element();
const calls = [];
const page = vm.createContext({
  document: { getElementById: field, createElement: element },
  async fetch(path, opts) {
    calls.push({ path, opts });
    return {
      ok: opts.headers.Authorization === 'Bearer sample-token',
      json: async () => path === '/config' ? { ssid: 'home', model: 'old', provider: 'openai', openai_host: 'gateway.local' } : { ok: true },
    };
  },
});
vm.runInContext(script, page);
assert.equal(calls.length, 0);
for (const token of ['wrong', 'sample-token']) {
  field('boot-token').value = token;
  page.loadConfig();
  page.loadConfig();
  await setImmediate();
  assert.equal(field('boot-token').value, '');
  assert.equal(field('settings').hidden, token === 'wrong');
  assert.equal(field('save-btn').disabled, token === 'wrong');
}
assert.deepEqual(calls.map(c => c.path), ['/config', '/config']);
assert.equal(field('openai-host').textContent, 'gateway.local');
assert.equal(field('gateway').hidden, false);
page.save();
assert.equal(calls.length, 2);
field('model').value = 'new';
field('clear-search_key').checked = true;
page.save();
await setImmediate();
const {path, opts} = calls.at(-1);
assert.equal(path, '/save');
assert.equal(opts.headers.Authorization, 'Bearer sample-token');
assert.equal(opts.redirect, 'error');
assert.deepEqual(JSON.parse(opts.body), {model: 'new', search_key: null});
field('oai_url').value = 'https://gateway.local/v1';
page.save();
await setImmediate();
assert.equal(JSON.parse(calls.at(-1).opts.body).provider, 'openai');
field('provider').value = 'gemini';
field('provider').onchange();
assert.equal(field('gateway').hidden, true);
page.save();
await setImmediate();
assert.equal(JSON.parse(calls.at(-1).opts.body).oai_url, undefined);
console.log('Onboarding UI passed');

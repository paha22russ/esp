const fs = require('fs'), assert = require('assert'), vm = require('vm');
const html = fs.readFileSync(__dirname + '/../data/index.html', 'utf8');
const start = html.indexOf('var encoderLockState');
const end = html.indexOf('\n        }', html.indexOf('function toggleEncoderLock()', start)) + 10;
const button = {}, message = {}, calls = [];
let actual = false, failSave = false;
const ctx = {
  statusRequestSequence: 4, setTimeout, clearTimeout,
  document: { getElementById: id => id === 'encoderLockButton' ? button : message },
  fetch: async (url, opts) => {
    assert.strictEqual(url, '/api/encoder/lock');
    calls.push(opts.method || 'GET');
    if (opts.method === 'POST') {
      if (failSave) return {ok:false,status:500};
      actual = JSON.parse(opts.body).locked;
      throw new Error('lost response');
    }
    return {ok:true, json:async () => ({locked:actual})};
  }
};
vm.runInNewContext(html.slice(start, end),ctx);
(async () => {
  ctx.updateEncoderLock(false);
  ctx.toggleEncoderLock();
  ctx.toggleEncoderLock();
  await new Promise(resolve => setImmediate(resolve));
  assert.deepStrictEqual(calls,['POST','GET']);
  assert.strictEqual(ctx.encoderLockState,true);
  assert.strictEqual(message.textContent,'');
  assert(!button.disabled);
  failSave = true;
  ctx.toggleEncoderLock();
  await new Promise(resolve => setImmediate(resolve));
  assert.deepStrictEqual(calls,['POST','GET','POST','GET']);
  assert.strictEqual(ctx.encoderLockState,true);
  assert(message.textContent.includes('сохранить'));
  console.log('PASS: encoder lock readback, duplicate taps, storage failure');
})().catch(err=>{console.error(err); process.exitCode=1;});

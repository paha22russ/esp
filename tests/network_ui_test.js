const fs = require('fs'), vm = require('vm'), assert = require('assert');
const html = fs.readFileSync(__dirname + '/../data/index.html','utf8');
const code = html.slice(html.indexOf('let statusRequestSequence'),html.indexOf('var encoderLockState'));
let pending=[], timers=[], scans=0, active=false;
const ctx={
  console:{error(){}}, AbortController,
  setTimeout:f=>timers.push(f),clearTimeout:()=>{},
  boilerTarget:{token:()=>0},homeTarget:{token:()=>0},
  fetch:(url,opts)=>new Promise(resolve=>pending.push({url,opts,resolve})),
  document:{hidden:false,getElementById:()=>({classList:{contains:()=>active}})}
};
vm.createContext(ctx);
vm.runInContext(code,ctx);
const tick=()=>new Promise(r=>setImmediate(r));
(async()=>{
  ctx.updateData();ctx.updateData();
  assert.strictEqual(pending.length,1);
  pending[0].resolve({ok:false,status:503});
  await tick();
  ctx.updateData();
  assert.strictEqual(pending.length,2);
  timers[1]();
  assert(pending[1].opts.signal.aborted);
  ctx.updateData();
  assert.strictEqual(pending.length,3);
  pending[1].resolve({ok:false,status:504});
  await tick(); ctx.updateData();
  assert.strictEqual(pending.length,3);
  const i=html.indexOf('function updateSensorTemperaturesInSelects()');
  vm.runInContext(html.slice(i,html.indexOf('\n        }',i)+10),ctx);
  ctx.updateSensorTemperaturesInSelects();
  assert.strictEqual(pending.length,3);
  active=true;ctx.updateSensorTemperaturesInSelects();
  assert.strictEqual(pending[3].url,'/api/sensors/scan');
  console.log('PASS: bounded requests, retry after error and timeout, no background sensor scan');
})().catch(e=>{console.error(e);process.exitCode=1;});

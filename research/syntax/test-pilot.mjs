/* Offline smoke test of the participant flow. No results are retained.
 * Node 22+ and an installed Chrome-compatible browser.
 */
import assert from 'node:assert/strict';
import {spawn} from 'node:child_process';
import {mkdtemp, mkdir, readFile, readdir, rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join, dirname} from 'node:path';
import {fileURLToPath, pathToFileURL} from 'node:url';

const here=dirname(fileURLToPath(import.meta.url));
const root=await mkdtemp(join(tmpdir(),'syntax-pilot-test-'));
const downloads=join(root,'downloads');
await mkdir(downloads);
const chrome=process.env.CHROME_BIN || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const child=spawn(chrome,[
 '--headless=new','--no-first-run','--disable-background-networking','--disable-sync',
 '--disable-default-apps','--no-default-browser-check','--remote-debugging-port=0',
 '--user-data-dir='+join(root,'profile'),pathToFileURL(join(here,'pilot.html')).href
],{stdio:'ignore'});
const sleep=ms=>new Promise(r=>setTimeout(r,ms));
async function until(action, message) {
 for(let i=0;i<100;i++){try {const x=await action();if(x)return x;}catch{}await sleep(100);}
 throw new Error(message);
}
let ws;
try {
 const port=await until(async()=> (await readFile(join(root,'profile','DevToolsActivePort'),'utf8')).split('\n')[0], 'Chrome did not start');
 const page=await until(async()=> (await (await fetch('http://127.0.0.1:'+port+'/json/list')).json()).find(p=>p.type==='page' && p.url.endsWith('/pilot.html')), 'No pilot page');
 ws=new WebSocket(page.webSocketDebuggerUrl);
 await new Promise((resolve,reject)=>{ws.addEventListener('open',resolve,{once:true});ws.addEventListener('error',reject,{once:true});});
 let seq=0;const pending=new Map();
 ws.addEventListener('message',e=>{const d=JSON.parse(e.data);if(!d.id)return;const p=pending.get(d.id);if(p){pending.delete(d.id);d.error?p.reject(new Error(d.error.message)):p.resolve(d.result);}});
 function command(method,params={}) {const id=++seq;return new Promise((resolve,reject)=>{pending.set(id,{resolve,reject});ws.send(JSON.stringify({id,method,params}));});}
 async function run(expression){const r=await command('Runtime.evaluate',{expression,returnByValue:true,awaitPromise:true});if(r.exceptionDetails)throw new Error(JSON.stringify(r.exceptionDetails));return r.result.value;}
 await command('Browser.setDownloadBehavior',{behavior:'allow',downloadPath:downloads});
 await until(()=>run('document.readyState === "complete" && typeof DATA === "object"'),'Pilot initialization failed');
 assert.equal(await run('document.getElementById("begin").disabled'),true);
 await run('document.getElementById("group").value="4"; document.getElementById("group").dispatchEvent(new Event("change")); document.getElementById("consent").click();');
 assert.equal(await run('document.getElementById("begin").disabled'),false);
 await run('document.getElementById("begin").click()');
 assert.equal(await run('document.getElementById("background").hidden'),false);
 await run('document.getElementById("language").value="TEST"; [...document.querySelectorAll("#pains input")].slice(0,3).forEach(x=>x.click());');
 assert.equal(await run('[...document.querySelectorAll("#pains input")].filter(x=>x.disabled).length'),9);
 await run('document.getElementById("startTasks").click(); document.getElementById("goTasks").click();');
 for(let i=0;i<20;i++){
  assert.equal(await run('index'),i);
  assert.equal(await run('document.getElementById("code").textContent===tasks[index].code'),true);
  await run('document.getElementById("answer").value="SMOKE TEST — not human data";');
  if(await run('tasks[index].id==="T10"')){
   await run('document.getElementById("edit").value += "\\n";document.getElementById("edit").dispatchEvent(new Event("input"));');
  }
  await run(i===2?'document.getElementById("skip").click()':'document.getElementById("next").click()');
 }
 assert.equal(await run('document.getElementById("finish").hidden'),false);
 await run('document.getElementById("lastPreference").value="B";document.getElementById("complete").click();');
 const file=await until(async()=>(await readdir(downloads)).find(f=>f.endsWith('.json')),'Download did not complete');
 const data=JSON.parse(await readFile(join(downloads,file),'utf8'));
 assert.equal(data.completed,true);assert.equal(data.group,4);assert.equal(data.responses.length,20);
 assert.equal(data.responses.filter(x=>x.skipped).length,1);assert.equal(data.responses.filter(x=>x.task_id==='T10'&&x.edit_events===1).length,1);
 assert.equal(new Set(data.responses.map(x=>x.task_id)).size,20);
 assert.equal(data.preferences.after,'B');assert.equal(data.background.pains.length,3);
 console.log('Browser smoke test: consent, group, pain limit, 20 tasks, skip, edit, export — OK. Synthetic test output deleted.');

 await command('Page.reload');
 await until(()=>run('document.readyState === "complete" && typeof DATA === "object" && !document.getElementById("intro").hidden'),'Pilot reload failed');
 await run('document.getElementById("group").value="2";document.getElementById("group").dispatchEvent(new Event("change"));document.getElementById("consent").click();document.getElementById("begin").click();document.getElementById("startTasks").click();document.getElementById("goTasks").click();document.querySelector("#taskPanel .stop").click();document.getElementById("partial").click()');
 const partialFile=await until(async()=>(await readdir(downloads)).find(f=>f.endsWith('.json')&&f!==file),'Partial download did not complete');
 const partial=JSON.parse(await readFile(join(downloads,partialFile),'utf8'));
 assert.equal(partial.completed,false);assert.equal(partial.group,2);assert.equal(partial.responses.length,1);assert.equal(partial.responses[0].interrupted,true);
 console.log('Browser smoke test: partial export — OK. Synthetic test output deleted.');
} finally {
 if(ws)ws.close();
 child.kill();
 await Promise.race([new Promise(r=>child.once('exit',r)),sleep(2000)]);
 await rm(root,{recursive:true,force:true});
}

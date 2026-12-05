#!/usr/bin/env node
// Exercise the shipped page's JavaScript with a tiny DOM/network fixture.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const html = fs.readFileSync(path.join(__dirname, '../main/firmware.html'), 'utf8');
const source = html.split('<script>')[1].split('</script>')[0];
const ready = {version:'test',build:'aaaa',pending:false,max_size:7340032,token:'before'};
async function fixture(states=[ready], upload={status:200, responseText:'{"build":"bbbb"}'}) {
  const nodes = Object.fromEntries([...html.matchAll(/id="([^"]+)"/g)].map(m=>[m[1], {
    disabled:['file','upload'].includes(m[1]), files:[], events:{},
    addEventListener(name, fn) {this.events[name]=fn;}
  }]));
  const posts=[];
  let last=states[states.length-1], sent=null;
  class XHR {
    headers={};
    upload={};
    open(method, url) {assert.equal(method,'POST');assert.equal(url,'/firmware/upload');}
    setRequestHeader(key,value) {this.headers[key]=value;}
    send(file) {sent={file,headers:this.headers};this.upload.onprogress({lengthComputable:true,loaded:file.size,total:file.size});Object.assign(this,upload);this.onload();}
  }
  vm.runInNewContext(source, {
    document:{getElementById:id=>{assert.ok(nodes[id],`Unknown element ${id}`);return nodes[id];}},
    window:{addEventListener(){}}, confirm:()=>true, AbortSignal,
    setTimeout:fn=>{queueMicrotask(fn);}, XMLHttpRequest:XHR,
    fetch:async(url,options)=>{if(options.method==='POST'){posts.push({url,options});return {ok:true,json:async()=>({revision:2})};}const value=states.length?states.shift():last;if(value.error)return {ok:false,status:value.error};return {ok:true,json:async()=>value};}
  });
  const settle=async()=>{for(let i=0;i<30;i++)await Promise.resolve();};
  await settle();
  return {nodes,settle,posts,sent:()=>sent};
}
(async()=>{
  let f=await fixture();assert.equal(f.nodes.version.textContent,'test');assert.equal(f.nodes.upload.disabled,true);
  const cert={name:'local-ca.pem',size:1200};
  f.nodes['ca-file'].files=[cert];f.nodes['ca-file'].events.change();
  await f.nodes['ca-upload'].events.click();
  assert.equal(f.posts[0].url,'/firmware/ca');assert.equal(f.posts[0].options.body,cert);
  assert.equal(f.posts[0].options.headers['X-OTA-Token'],'before');
  assert.equal(f.nodes['ca-remove'].disabled,false);
  await f.nodes['ca-remove'].events.click();assert.equal(f.posts[1].options.body,'');
  assert.equal(f.nodes['ca-remove'].disabled,true);
  assert.equal(f.nodes['source-mode'].value,'off');assert.equal(f.nodes['url-trust'].hidden,true);
  f.nodes['source-mode'].value='url';f.nodes['source-mode'].events.change();
  assert.equal(f.nodes['url-fields'].hidden,false);assert.equal(f.nodes['github-fields'].hidden,true);assert.equal(f.nodes['url-trust'].hidden,false);
  f.nodes.source.value='https://panel.example/firmware.bin';await f.nodes['save-source'].events.click();
  assert.equal(f.posts[2].url,'/firmware/source');assert.equal(f.posts[2].options.body,f.nodes.source.value);
  // GitHub releases: default repository, a fork, and Off.
  f.nodes['source-mode'].value='github';f.nodes['source-mode'].events.change();
  assert.equal(f.nodes['github-fields'].hidden,false);assert.equal(f.nodes['url-trust'].hidden,true);
  f.nodes['source-repo'].value='';await f.nodes['save-source'].events.click();
  assert.equal(f.posts[3].options.body,'github');assert.equal(f.nodes['source-repo'].value,'StealthCat/esp-home-panel');
  f.nodes['source-repo'].value=' someone/esp-home-panel ';await f.nodes['save-source'].events.click();
  assert.equal(f.posts[4].options.body,'github:someone/esp-home-panel');
  f.nodes['source-mode'].value='off';f.nodes['source-mode'].events.change();await f.nodes['save-source'].events.click();
  assert.equal(f.posts[5].options.body,'');assert.match(f.nodes['source-status'].textContent,/disabled/);
  f.nodes['source-mode'].value='url';f.nodes.source.value='';await f.nodes['save-source'].events.click();
  assert.equal(f.posts.length,6);assert.match(f.nodes['source-status'].textContent,/Enter the firmware image URL/);
  f.nodes.file.files=[{name:'firmware.bin',size:8000000}];f.nodes.file.events.change();assert.equal(f.nodes.upload.disabled,true);
  f.nodes.file.files=[{name:'firmware.bin',size:4096}];f.nodes.file.events.change();assert.equal(f.nodes.upload.disabled,false);
  f=await fixture([{error:403}]);assert.match(f.nodes.status.textContent,/administrator password/);assert.equal(f.nodes.file.disabled,true);
  f=await fixture([ready],{status:400,responseText:'Image rejected'});
  f.nodes.file.files=[{name:'firmware.bin',size:4096}];f.nodes.upload.events.click();await f.settle();
  assert.equal(f.nodes.status.textContent,'Image rejected');assert.equal(f.nodes.file.disabled,false);
  f=await fixture([ready,{...ready,token:'after',build:'bbbb',pending:true},{...ready,token:'after',build:'bbbb'}]);
  f.nodes.file.files=[{name:'firmware.bin',size:4096}];f.nodes.upload.events.click();await f.settle();
  assert.equal(f.sent().headers['X-OTA-Token'],'before');assert.equal(f.sent().headers['Content-Type'],'application/octet-stream');
  assert.match(f.nodes.status.textContent,/Update complete/);assert.equal(f.nodes.progress.value,100);
  f=await fixture([ready,{...ready,token:'after'}]);f.nodes.file.files=[{name:'firmware.bin',size:4096}];f.nodes.upload.events.click();await f.settle();
  assert.match(f.nodes.status.textContent,/rolled back/);
  // Server firmware panel: shows what the HTTPS update source offers.
  const remote={...ready,project:'esp_home_panel_7c',remote_state:'older',remote_version:'0.9.0',remote_project:'esp_home_panel_7c',remote_build:'cccc'.repeat(16),remote_size:2097152,remote_age_s:600,remote_detail:''};
  f=await fixture([remote]);
  assert.match(f.nodes['remote-state'].textContent,/older version/);
  assert.equal(f.nodes['remote-version'].textContent,'0.9.0');
  assert.equal(f.nodes['remote-size'].textContent,'2.00 MiB');
  assert.equal(f.nodes['remote-age'].textContent,'10 min ago');
  assert.equal(f.nodes['check-now'].disabled,false);
  f=await fixture([{...ready,remote_state:'not_checked',remote_age_s:-1},{...remote,remote_revision:1,remote_age_s:0},{...remote,remote_revision:2,remote_state:'current',remote_version:'test',remote_build:'aaaa',remote_age_s:0}]);
  assert.equal(f.nodes['remote-age'].textContent,'Never');assert.equal(f.nodes['remote-version'].textContent,'—');
  await f.nodes['check-now'].events.click();
  assert.equal(f.posts[0].url,'/firmware/check');assert.equal(f.posts[0].options.headers['X-OTA-Token'],'before');
  assert.match(f.nodes['remote-state'].textContent,/Up to date/);assert.equal(f.nodes['remote-build'].textContent,'aaaa (installed)');
  assert.equal(f.nodes['check-status'].textContent,'Check complete.');
  // A panel on GitHub releases shows its source and the release version before any download.
  f=await fixture([{...ready,update_mode:'github',update_repo:'StealthCat/esp-home-panel',remote_state:'current',remote_version:'test',remote_size:3670016,remote_age_s:5}]);
  assert.equal(f.nodes['source-mode'].value,'github');assert.equal(f.nodes['source-repo'].value,'StealthCat/esp-home-panel');
  assert.equal(f.nodes['remote-source'].textContent,'GitHub releases · StealthCat/esp-home-panel');
  assert.equal(f.nodes['remote-version'].textContent,'test');assert.equal(f.nodes['remote-build'].textContent,'—');
  assert.equal(f.nodes['url-trust'].hidden,true);
  f=await fixture([{...ready,remote_state:'error',remote_http:404,remote_detail:'Server returned HTTP 404',remote_age_s:30}]);
  assert.match(f.nodes['remote-state'].textContent,/failed — Server returned HTTP 404/);assert.equal(f.nodes['remote-state'].className,'error');
  assert.equal(f.nodes['remote-age'].textContent,'Just now');
  console.log('Firmware page checks passed: initial state, limits, password setup, errors, progress, restart, rollback result and update-server status');
})().catch(error=>{console.error(error);process.exitCode=1;});

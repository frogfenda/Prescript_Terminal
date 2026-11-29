// Render the approved self-contained web preview at 4x, then downsample to RGB565.
// Usage: node scripts/render_boot_animation.mjs <output-directory>
// Requires Node and Edge/Chromium; BOOT_BROWSER can override the browser path.
import {readFile,writeFile,mkdir,access} from 'node:fs/promises';
import {createServer} from 'node:http';
import {spawn} from 'node:child_process';
import {dirname,resolve} from 'node:path';
import {fileURLToPath} from 'node:url';
import assert from 'node:assert/strict';

const root=resolve(dirname(fileURLToPath(import.meta.url)),'..');
if (!process.argv[2]) throw Error('Usage: node scripts/render_boot_animation.mjs <output-directory>');
const out=resolve(process.argv[2]);
const staticOnly=process.argv.includes('--static');
await mkdir(out,{recursive:true});
await import('./build_boot_preview.mjs');
const preview=await readFile(resolve(root,'assets/boot/preview.html'),'utf8');
const finalFrame=240;
const html=preview.replace('</body>',`<script>
bootPreview.pause();
const svg=document.querySelector('#screen > svg');
const output=document.createElement('canvas');output.width=428;output.height=142;
const hi=document.createElement('canvas');hi.width=1712;hi.height=568;
const hiCtx=hi.getContext('2d'),ctx=output.getContext('2d',{willReadFrequently:true});
svg.setAttribute('width','1712');svg.setAttribute('height','568');
window.raster=async n=>{
 bootPreview.seek(n/60);
 const xml=new XMLSerializer().serializeToString(svg),url=URL.createObjectURL(new Blob([xml],{type:'image/svg+xml'}));
 const image=new Image();image.src=url;
 try {
  await image.decode();hiCtx.clearRect(0,0,1712,568);hiCtx.drawImage(image,0,0);
  ctx.fillStyle='#000';ctx.fillRect(0,0,428,142);
  ctx.imageSmoothingEnabled=true;ctx.imageSmoothingQuality='high';ctx.drawImage(hi,0,0,428,142);
 } finally {URL.revokeObjectURL(url)}
 const pixels=ctx.getImageData(0,0,428,142).data,bytes=new Uint8Array(428*142*2);
 for(let p=0,j=0;p<pixels.length;p+=4,j+=2){const c=((pixels[p]>>3)<<11)|((pixels[p+1]>>2)<<5)|(pixels[p+2]>>3);bytes[j]=c&255;bytes[j+1]=c>>8}
 let binary='';for(let i=0;i<bytes.length;i+=8192)binary+=String.fromCharCode(...bytes.subarray(i,i+8192));
 return btoa(binary);
};
window.finalPng=()=>output.toDataURL('image/png').split(',')[1];
window.finalSvg=()=>{svg.setAttribute('width','428');svg.setAttribute('height','142');return new XMLSerializer().serializeToString(svg)};
window.ready=true;</script></body>`);
const server=createServer((req,res)=>{res.setHeader('Content-Type','text/html; charset=utf-8');res.end(html)});
await new Promise(r=>server.listen(0,'127.0.0.1',r));
const url=`http://127.0.0.1:${server.address().port}`;
const candidates=[process.env.BOOT_BROWSER,'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe','C:/Program Files/Google/Chrome/Application/chrome.exe','/usr/bin/chromium','/usr/bin/google-chrome'].filter(Boolean);
let binary;
for(const candidate of candidates){try{await access(candidate);binary=candidate;break}catch{}}
if(!binary){server.close();throw Error('Set BOOT_BROWSER to an Edge/Chromium executable')}
const debug=19658,wait=ms=>new Promise(r=>setTimeout(r,ms));
const browser=spawn(binary,['--headless=new','--disable-gpu','--no-first-run','--no-default-browser-check',`--remote-debugging-port=${debug}`,`--user-data-dir=${resolve(out,'edge-vector-render')}`,'about:blank'],{windowsHide:true,stdio:'ignore'});
let socket;
try {
 let page;
 for(let i=0;i<100;i++){try{page=await(await fetch(`http://127.0.0.1:${debug}/json/new?${encodeURIComponent(url)}`,{method:'PUT'})).json();break}catch{await wait(100)}}
 assert(page?.webSocketDebuggerUrl,'Headless browser did not start');
 socket=new WebSocket(page.webSocketDebuggerUrl);
 await new Promise((r,j)=>{socket.onopen=r;socket.onerror=j});
 let seq=0;const pending=new Map(),errors=[];
 socket.onmessage=event=>{const m=JSON.parse(event.data);if(m.id){const p=pending.get(m.id);pending.delete(m.id);m.error?p.reject(Error(JSON.stringify(m.error))):p.resolve(m.result)}else if(m.method==='Runtime.exceptionThrown')errors.push(m.params.exceptionDetails)};
 const cdp=(method,params={})=>new Promise((resolve,reject)=>{const id=++seq;pending.set(id,{resolve,reject});socket.send(JSON.stringify({id,method,params}))});
 const evaluate=async expression=>{const r=await cdp('Runtime.evaluate',{expression,returnByValue:true,awaitPromise:true});if(r.exceptionDetails)throw Error(JSON.stringify(r.exceptionDetails));return r.result.value};
 await cdp('Runtime.enable');
 for(let i=0;i<100;i++){if(await evaluate('Boolean(window.ready)'))break;await wait(100)}
 assert.equal(await evaluate('bootPreview.duration'),finalFrame/60);
 for(let n=staticOnly?finalFrame:0;n<=finalFrame;n++){
  const encoded=await evaluate(`window.raster(${n})`);
  const bytes=Buffer.from(encoded,'base64');assert.equal(bytes.length,428*142*2);
  await writeFile(resolve(out,`frame-${String(n).padStart(3,'0')}.rgb`),bytes);
  if(n%60===0)console.log(`Rendered vector frame ${n}/${finalFrame}`);
 }
 await writeFile(resolve(out,'vector-final.png'),Buffer.from(await evaluate('window.finalPng()'),'base64'));
 await writeFile(resolve(out,'vector-final.svg'),await evaluate('window.finalSvg()'));
 assert.deepEqual(errors,[]);
 console.log(staticOnly?'Rendered final SVG frame.':`PASS: ${finalFrame+1} frames from the approved web preview, 4x antialiasing and warm halo.`);
 await cdp('Browser.close').catch(()=>{});
} finally {socket?.close();browser.kill();server.close()}

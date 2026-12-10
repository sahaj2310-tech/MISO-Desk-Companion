// MISO's phone control centre: served by MISO itself (http://<MISO's IP>/) to phones on the same Wi-Fi.
// Opened by scanning the QR code MISO shows when you hold its head. The phone can also be MISO's voice:
// it speaks MISO's AI answers out loud (browser speech, no app needed).
#pragma once
const char PHONE_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>MISO control centre</title>
<style>
:root{--bg:#f2f5f7;--card:#fff;--card2:#eef2f5;--fg:#141b22;--muted:#5d6a77;--line:#dbe2e8;--acc:#0a8fb0;--accfg:#fff;--ok:#12915a;--warn:#b8650a;--bad:#cc2f2f}
@media (prefers-color-scheme:dark){:root{--bg:#0c1116;--card:#141b22;--card2:#1b242d;--fg:#e6edf3;--muted:#8e9cab;--line:#26313c;--acc:#1fc4e6;--accfg:#04161c;--ok:#3ccf8e;--warn:#f0a24a;--bad:#ff6b6b}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
.wrap{max-width:560px;margin:0 auto;padding:14px max(14px,env(safe-area-inset-left)) 30px;display:flex;flex-direction:column;gap:12px}
header{display:flex;align-items:center;gap:10px}h1{font-size:22px;margin:0;letter-spacing:-.01em}
.pill{margin-left:auto;font-size:12px;padding:4px 10px;border-radius:99px;border:1px solid var(--line);background:var(--card);color:var(--muted);display:flex;gap:6px;align-items:center}
.dot{width:8px;height:8px;border-radius:50%;background:var(--bad)}.on .dot{background:var(--ok)}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:12px}
h2{font-size:12px;letter-spacing:.07em;text-transform:uppercase;color:var(--muted);margin:0 0 8px}
button{font:inherit;color:inherit;border:1px solid var(--line);background:var(--card2);border-radius:10px;padding:9px 10px;cursor:pointer;touch-action:manipulation}
button:active{transform:scale(.97)}.pri{background:var(--acc);color:var(--accfg);border-color:transparent;font-weight:600}
.grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:7px}.grid4{grid-template-columns:repeat(4,minmax(0,1fr))}
.voice{display:flex;gap:10px;align-items:center}.voice p{margin:0;flex:1;font-size:13px;color:var(--muted)}
.bubbles{list-style:none;margin:0 0 8px;padding:0;display:flex;flex-direction:column;gap:6px;max-height:240px;overflow:auto}
.bubbles li{max-width:88%;padding:7px 11px;border-radius:13px;font-size:14px}
.me{align-self:flex-end;background:var(--acc);color:var(--accfg)}.bot{align-self:flex-start;background:var(--card2)}
.typing{color:var(--muted);font-style:italic}.err{color:var(--bad)}
form{display:flex;gap:7px}input{flex:1;min-width:0;font:inherit;padding:9px 10px;border-radius:10px;border:1px solid var(--line);background:var(--card2);color:var(--fg)}
.sens{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:7px}
.s{background:var(--card2);border-radius:10px;padding:8px}.s b{display:block;font-size:19px;font-variant-numeric:tabular-nums}.s span{font-size:11px;color:var(--muted)}
.face{display:flex;align-items:center;gap:10px;font-size:14px}.fd{width:30px;height:30px;border-radius:9px;background:#00dcff;flex:none}
.sw{display:inline-block;width:9px;height:9px;border-radius:50%;margin-right:5px}
.hint{font-size:12px;color:var(--muted);margin:6px 0 0}footer{text-align:center;color:var(--muted);font-size:12px}
</style></head><body><div class="wrap">
<header><h1>MISO</h1><span class="pill" id="conn"><span class="dot"></span><span id="connT">connecting…</span></span></header>

<div class="card voice"><p id="voiceT">Let this phone be MISO's voice: it reads MISO's answers out loud.</p><button class="pri" id="voiceBtn">Turn on</button></div>

<div class="card"><h2>Ask MISO <span id="aiT" style="text-transform:none;letter-spacing:0;font-weight:400"></span></h2>
<ul class="bubbles" id="bubbles"><li class="bot">Hi! I'm MISO. Ask me anything.</li></ul>
<form id="askF"><input id="askT" placeholder="Type, or use your keyboard's mic" autocomplete="off" maxlength="300"><button class="pri">Ask</button></form>
<p class="hint">Tip: tap your keyboard's mic to speak your question.</p></div>

<div class="card"><h2>Right now</h2>
<div class="face"><div class="fd" id="fd"></div><div><b id="mood">–</b><div class="hint" id="fx" style="margin:0"></div></div></div>
<div class="sens" style="margin-top:9px">
<div class="s"><b id="vT">–</b><span>°C</span></div><div class="s"><b id="vH">–</b><span>% humidity</span></div><div class="s"><b id="vN">–</b><span>dB noise</span></div>
<div class="s"><b id="vA">–</b><span>mV air</span></div><div class="s"><b id="vL">–</b><span>mV light (↑ dark)</span></div><div class="s"><b id="vD">–</b><span>cm in front</span></div>
<div class="s"><b id="vK">–</b><span>knocks</span></div><div class="s"><b id="vO">–</b><span>touches</span></div><div class="s"><b id="vB">–</b><span>dB noise</span></div>
</div></div>

<div class="card"><h2>Face</h2><div class="grid">
<button data-c="n"><span class="sw" style="background:#00DCFF"></span>Normal</button><button data-c="h"><span class="sw" style="background:#FFD23F"></span>Happy</button><button data-c="u"><span class="sw" style="background:#FF5FD2"></span>Surprised</button>
<button data-c="s"><span class="sw" style="background:#3D6BFF"></span>Sad</button><button data-c="a"><span class="sw" style="background:#FF2D2D"></span>Angry</button><button data-c="t"><span class="sw" style="background:#A67CFF"></span>Tired</button>
</div></div>

<div class="card"><h2>Sounds &amp; moves</h2><div class="grid grid4">
<button data-c="*g">Hello</button><button data-c="*h">Happy</button><button data-c="*l">Laugh</button><button data-c="*q">Question</button>
<button data-c="*u">Whoa</button><button data-c="*y">Yes</button><button data-c="*n">No</button><button data-c="*s">Sad</button>
<button data-c="*t">Sleepy</button><button data-c="*a">Grumble</button><button data-c="*b">Babble</button><button data-c="*x">Quiet</button>
</div>
<form id="sayF" style="margin-top:8px"><input id="sayT" placeholder="Make MISO say something" maxlength="140" autocomplete="off"><button>Say</button></form></div>

<div class="card"><h2>Head</h2><div class="grid">
<button data-c="!t">Look around</button><button data-c="k">↑ Up</button><button data-c="!y">Nod</button>
<button data-c="l">← Left</button><button data-c="c">• Centre</button><button data-c="r">Right →</button>
<button data-c="!n">Shake</button><button data-c="j">↓ Down</button><button data-c="b">Blink</button>
</div></div>

<div class="card"><h2>Play a reaction</h2><div class="grid">
<button data-c="&amp;f">Fog</button><button data-c="&amp;h">Fire</button><button data-c="&amp;w">Sweat</button>
<button data-c="&amp;d">Dizzy</button><button data-c="&amp;s">Stinky</button><button data-c="&amp;l">Startled</button>
<button data-c="&amp;a">Hello</button><button data-c="&amp;c">Cross-eyed</button><button data-c="&amp;o">Knocked out</button>
</div></div>
<footer>MISO · made by Sahaj</footer>
</div>
<script>
const $=s=>document.querySelector(s);
const MOOD={normal:'#00DCFF',happy:'#FFD23F',surprised:'#FF5FD2',sad:'#3D6BFF',angry:'#FF2D2D',tired:'#A67CFF'};
let voiceOn=false,saySeq=-1,pending=null,aiOn=false;try{voiceOn=localStorage.getItem('misoVoice')==='1'}catch(e){}
const cmd=c=>fetch('/api/cmd',{method:'POST',body:c}).catch(()=>{});
document.addEventListener('click',e=>{const b=e.target.closest('[data-c]');if(b)cmd(b.dataset.c)});
function speak(t,lang){if(!voiceOn||!('speechSynthesis'in window))return;speechSynthesis.cancel();const u=new SpeechSynthesisUtterance(t);u.lang=lang==='ko'?'ko-KR':'en-US';
const v=speechSynthesis.getVoices().find(x=>x.lang.replace('_','-').startsWith(u.lang.slice(0,2)));if(v)u.voice=v;u.pitch=1.25;u.rate=1.02;
u.onstart=()=>cmd('{1;');u.onend=u.onerror=()=>cmd('{0;');speechSynthesis.speak(u)}
function voiceUI(){$('#voiceT').textContent=voiceOn?"This phone is MISO's voice: answers are read out loud.":"Let this phone be MISO's voice: it reads MISO's answers out loud.";$('#voiceBtn').textContent=voiceOn?'Turn off':'Turn on';$('#voiceBtn').className=voiceOn?'':'pri'}
$('#voiceBtn').onclick=()=>{voiceOn=!voiceOn;try{localStorage.setItem('misoVoice',voiceOn?'1':'0')}catch(e){}voiceUI();if(voiceOn)speak("Hi! I'm MISO. I'll talk through this phone.",'en');else speechSynthesis.cancel()};
voiceUI();if('speechSynthesis'in window)speechSynthesis.getVoices();
function bubble(cls,t){const li=document.createElement('li');li.className=cls;li.textContent=t;const ul=$('#bubbles');ul.appendChild(li);ul.scrollTop=ul.scrollHeight;return li}
$('#askF').onsubmit=async e=>{e.preventDefault();const q=$('#askT').value.trim();if(!q)return;$('#askT').value='';bubble('me',q);
if(!aiOn){bubble('bot err',"MISO's AI isn't reachable right now (no internet on MISO, or no AI key). Faces, sounds and moves still work.");return}
const el=bubble('bot typing','MISO is thinking…');
try{const r=await(await fetch('/api/ask',{method:'POST',body:q})).json();
if(r.offline||r.busy){el.textContent=r.busy?'MISO is still answering the last question. Ask again in a moment.':"MISO's AI isn't reachable right now.";el.className='bot err';return}
pending={id:String(r.id),el};
setTimeout(()=>{if(pending&&pending.el===el){el.textContent="No answer: MISO's AI (the laptop app) isn't connected right now.";el.className='bot err';pending=null}},30000)}
catch(err){el.textContent='MISO is not reachable.';el.className='bot err'}};
$('#sayF').onsubmit=e=>{e.preventDefault();const t=$('#sayT').value.replace(/[;\r\n]/g,' ').trim();if(!t)return;cmd('$'+t+';');speak(t,'en');$('#sayT').select()};
function heard(raw){const p=raw.split('|');const id=p[0],lang=p[1],t=p.slice(2).join('|');if(!t)return;
if(pending&&pending.id===id){pending.el.remove();pending=null;bubble('bot',t)}else if(id!=='0')bubble('bot',t);else bubble('bot',t);speak(t,lang)}
const v=(x,u)=>x==null?'–':x;
function show(d){aiOn=d.ai==='laptop'||d.ai==='miso';$('#aiT').textContent=d.ai==='laptop'?'· AI ready (via the laptop)':d.ai==='miso'?'· AI ready':'· AI offline';$('#mood').textContent=d.asleep?'asleep':d.mood;$('#fd').style.background=MOOD[d.mood]||'#00DCFF';
$('#fx').textContent=d.fx&&d.fx!=='none'?'reacting: '+d.fx:'';
$('#vT').textContent=v(d.t);$('#vH').textContent=v(d.h);$('#vN').textContent=v(d.noise);$('#vA').textContent=v(d.air);$('#vL').textContent=v(d.light);
$('#vD').textContent=v(d.dist);$('#vK').textContent=v(d.knocks);$('#vO').textContent=v(d.touches);$('#vB').textContent=v(d.noise)}
async function poll(){try{const d=await(await fetch('/api/state',{cache:'no-store'})).json();show(d);$('#conn').className='pill on';$('#connT').textContent='connected';
if(saySeq<0)saySeq=d.saySeq;else if(d.saySeq!==saySeq){saySeq=d.saySeq;const s=await(await fetch('/api/say',{cache:'no-store'})).json();heard(s.text||'')}}
catch(e){$('#conn').className='pill';$('#connT').textContent='not connected'}setTimeout(poll,1200)}
poll();
</script></body></html>)HTML";

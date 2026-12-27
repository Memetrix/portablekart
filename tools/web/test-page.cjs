// The whole page in a real browser with your own dump: node tools/web/test-page.cjs chrome|chromium|firefox|webkit dump.nds [cancel]
// URL_=https://... tests a published page. Results: shots/, out-<browser>.zip
const {chromium,firefox,webkit}=require('playwright');const http=require('http'),fs=require('fs'),path=require('path'),crypto=require('crypto');
const [,,eng,dump,mode]=process.argv;fs.mkdirSync('shots',{recursive:true});const root=process.env.SITE||__dirname+'/../../docs';
const T={'.html':'text/html','.js':'text/javascript','.mjs':'text/javascript','.wasm':'application/wasm','.json':'application/json','.png':'image/png','.css':'text/css','.svg':'image/svg+xml','.webp':'image/webp'};
(async()=>{
 let srv,base=process.env.URL_;const reqs=[];
 if(!base){srv=http.createServer((q,r)=>{const p=path.join(root,decodeURIComponent(q.url.split('?')[0]).replace(/\/$/,'/index.html'));fs.readFile(p,(e,d)=>{if(e){r.writeHead(404);r.end();return}r.writeHead(200,{'content-type':T[path.extname(p)]||'application/octet-stream'});r.end(d)})});await new Promise(k=>srv.listen(0,'127.0.0.1',k));base='http://127.0.0.1:'+srv.address().port+'/';}
 const b=eng==='chrome'?await chromium.launch({channel:'chrome',headless:true,args:['--mute-audio']}):await {chromium,firefox,webkit}[eng].launch({headless:true});
 const ctx=await b.newContext({acceptDownloads:true,viewport:{width:1100,height:900}});const pg=await ctx.newPage();
 pg.on('console',m=>console.log('console',m.type(),m.text().slice(0,300)));pg.on('pageerror',e=>console.log('pageerror',e.message));
 pg.on('request',r=>{reqs.push(r.method()+' '+r.url().replace(base,'/'));});
 await pg.goto(base);await pg.screenshot({path:`shots/${eng}-start.png`,fullPage:true});
 const t=Date.now();await pg.setInputFiles('#dump',dump);let last='';
 for(;;){const s=await pg.textContent('#status');if(s!==last){console.log(((Date.now()-t)/1000).toFixed(0)+'s',s);last=s;}
  if(!(await pg.isHidden('#result')))break;if(Date.now()-t>1.5e6)break;
  if(mode==='cancel'&&/Compiling/.test(s)){await pg.click('#cancel');await pg.waitForTimeout(500);console.log(await pg.textContent('#status'));break;}
  await pg.waitForTimeout(300);}
 console.log('RESULT',await pg.textContent('#title'),'|',await pg.textContent('#text'),((Date.now()-t)/1000).toFixed(1)+'s');
 await pg.screenshot({path:`shots/${eng}-end.png`,fullPage:true});
 if(!(await pg.isHidden('#save'))){const [d]=await Promise.all([pg.waitForEvent('download'),pg.click('#save')]);await d.saveAs(`out-${eng}.zip`);console.log('zip',d.suggestedFilename(),fs.statSync(`out-${eng}.zip`).size);}
 console.log('non-GET or foreign:',reqs.filter(r=>!r.startsWith('GET /')&&!r.includes('blob:')).length,'requests',reqs.length);
 await b.close();if(srv)srv.close();
})().catch(e=>{console.error(e);process.exit(1)});

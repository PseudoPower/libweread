import { $, node as element, origins, imageURL } from '/shared/dom.js'
const panel=window.parent!==window
const send=type=>window.parent.postMessage(type,location.origin)
let logs=[],st={},current={},view='network',paused=false,seq=0
const bytes=n=>n>=1048576?(n/1048576).toFixed(2)+' MiB':n>=1024?(n/1024).toFixed(1)+' KiB':n+' B'
const show=el=>$(el).hidden=false
const fmt=data=>JSON.stringify(data,null,2)
const node=(name,text,cls)=>element(name,cls,text)
function render(){
  $('readOrigin').textContent='当前来源 · '+(origins[current.origin]||'尚未读取')
  $('log').hidden=view==='objects'
  $('data').hidden=view!=='objects'
  $('details').textContent=fmt({...current,session:st})
  if(view==='objects'){
    const source={offline:'章节缓存',epub:'本地 EPUB',embedded:'章节 ZIP',tar:'图片 TAR',remote:'单图请求',cache:'本地缓存',missing:'缺图'}
    $('images').replaceChildren(...(current.images||[]).map((image,i)=>{
      const line=node('div','','asset')
      const title=image.alt||('插图 '+(i+1))
      const link=node(image.key?'a':'span',title)
      if(image.key){
        link.href=imageURL(current.book.id,current.chapter.uid,image)
        link.target='_blank'
        link.rel='noopener'
      }
      line.append(link,node('span',source[image.source],image.key?'result':'bad'))
      return line
    }))
    return
  }
  const open=new Set([...document.querySelectorAll('details[open]')].map(d=>d.id))
  const items=document.createDocumentFragment()
  for(const row of logs.slice().reverse()){
    const fail=row.error||row.code<0||row.status>=400
    if((row.method==='LIB')!==(view==='library')||$('errors').checked&&!fail)continue
    const entry=node('details','')
    entry.id='log-'+row.id
    entry.open=open.has(entry.id)
    const head=node('summary','')
    const info=node('div','','info')
    info.append(node('span',row.at.substring(11,19)),node('span',row.durationMs.toFixed(2)+' ms'),node('span',row.bytes?bytes(row.bytes):row.mode))
    const result=row.method==='LIB'?(row.error?.code||row.error?.name||'OK'):(row.status||row.code)
    head.append(node('span',row.method,'method '+(row.method==='POST'?'post':'')),node('span',row.path,'path'),node('span',result,fail?'bad':'result'),info)
    entry.append(head,node('pre',fmt(row)))
    items.append(entry)
  }
  if(!items.childElementCount)items.append(node('p',$('errors').checked?'暂无错误':'暂无记录，操作阅读器后将在此显示'))
  $('list').replaceChildren(items)
}
async function refresh(){
  if(paused)return
  const order=++seq
  try {
    const data=await (await fetch('/api/debug/logs')).json()
    if(order!==seq||paused)return
    logs=data
    render()
  }catch{$('flag').textContent='连接已断开'}
}
$('close').hidden=$('pop').hidden=!panel
$('close').onclick=()=>send('close')
window.onkeydown=e=>{if(panel&&e.key==='Escape')send('close')}
$('pause').onclick=()=>{
  paused=!paused
  $('pause').textContent=paused?'继续':'暂停'
  if(!paused)refresh()
}
$('clear').onclick=async()=>{
  await fetch('/api/debug/logs',{method:'DELETE',headers:{'X-WeRead':'local'}})
  logs=[];render()
}
$('errors').onchange=render
for(const id of ['network','library','objects'])$(id).onclick=()=>{
  $(view).classList.remove('active')
  view=id;$(view).classList.add('active')
  render()
}
if(panel){
  show('actions')
  window.onmessage=e=>{
    if(e.origin!==location.origin||e.source!==window.parent)return
    current=e.data
    for(const id of ['batch','full'])$(id).classList.toggle('active',current.shelfMode===id)
    for(const id of ['preview','meta'])$(id).classList.toggle('active',current[id])
    for(const id of ['preview','meta','reload'])$(id).disabled=!current.chapter||id==='meta'&&current.book.format!=='epub'
    render()
  }
  for(const id of ['batch','full','preview','meta','reload'])$(id).onclick=()=>send(id)
  send('ready')
}
$('toggleNetwork').onclick=async()=>{
  const button=$('toggleNetwork')
  button.disabled=true
  try{
    const res=await fetch('/api/debug/network?offline='+Number(!st.networkOff),{method:'POST',headers:{'X-WeRead':'local'}})
    if(!res.ok)$('flag').textContent=(await res.json()).error.message
  } catch { $('flag').textContent='连接已断开' }
  finally { button.disabled=false }
}
const stream=new EventSource('/api/events')
let revision
stream.onmessage=e=>{
  const {reading, ...session}=JSON.parse(e.data)
  st=session
  if(!panel)current=reading||{}
  $('toggleNetwork').textContent=st.networkOff?'恢复联网':'模拟断网'
  $('toggleNetwork').setAttribute('aria-pressed',String(st.networkOff))
  $('flag').textContent=st.networkOff?'已模拟断网':st.mode==='demo'?'离线演示':'本地服务'
  $('live').textContent=bytes(st.memory.live)
  $('peak').textContent=bytes(st.memory.peak)
  $('allocations').textContent=st.memory.allocations
  if(revision!==e.lastEventId){revision=e.lastEventId;refresh()}
}
stream.onerror=()=>{$('flag').textContent='重新连接中';revision=null}

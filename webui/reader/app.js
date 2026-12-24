import { downloads } from '/reader/downloads.js'
import { $, node, origins } from '/shared/dom.js'
import { renderContent, changeImages } from '/reader/content.js'
const paths = {
  download:'M12 3v12m-5-5 5 5 5-5M4 15v4a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-4',
  panel:'M4 4h16a1 1 0 0 1 1 1v14a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1V5a1 1 0 0 1 1-1ZM9 4v16',
  library:'M4 4v16M8 4v16M12 6v14M16 4l4 16',
  list:'M4 6h1m4 0h11M4 12h1m4 0h11M4 18h1m4 0h11',
  search:'M18 10.5a7.5 7.5 0 1 1-15 0 7.5 7.5 0 0 1 15 0ZM16 16l5 5',
  refresh:'M20 5v5h-5M4 19v-5h5M4.5 9a8 8 0 0 1 15-1l.5 2M4 14l.5 2a8 8 0 0 0 15-1',
  person:'M16 8a4 4 0 1 1-8 0 4 4 0 0 1 8 0ZM5 20a7 6 0 0 1 14 0',
  right:'m9 5 7 7-7 7',left:'m15 5-7 7 7 7',
  terminal:'M4 4h16q1 0 1 1v14q0 1-1 1H4q-1 0-1-1V5q0-1 1-1Zm3 5 3 3-3 3m6 0h4',
  moon:'M20 14.2A8.6 8.6 0 0 1 9.8 4 8.5 8.5 0 1 0 20 14.2Z',
  sun:'M17 12a5 5 0 1 1-10 0 5 5 0 1 1 10 0Zm-5-9V1m0 22v-2M3 12H1m22 0h-2M5 5 4 4m16 16-1-1m0-14 1-1M4 20l1-1',
  playing:'M5 10v6m5-11v14m5-11v9m5-6v3'
}
function icon(el, name) {
  // Icons use only the hard-coded paths above. All remote data is inserted as text.
  el.innerHTML = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="'+paths[name]+'"/></svg>'
}
document.querySelectorAll('[data-i]').forEach(el=>{icon(el,el.dataset.i);if(el.title)el.setAttribute('aria-label',el.title)})
async function api(path,method='GET') {
  const res=await fetch('/api/'+path,{method,headers:{'X-WeRead':'local'}})
  const data=await res.json()
  if(!res.ok) throw Object.assign(new Error(data.error.message),data.error)
  return data
}
const article=document.querySelector('article'), viewport=$('viewport')
const mobile=matchMedia('(max-width:800px)')
const rail=open=>document.body.classList.toggle('closed',!open)
rail(!mobile.matches)
mobile.onchange=()=>rail(!mobile.matches)
$('collapse').onclick=$('overlay').onclick=()=>rail(false)
$('expand').onclick=()=>rail(true)

let books=[],chapters=[],book,chapter,content,state,tab='shelf',generation=0,raw=false
let shelfMode='batch',preview=false,meta=false,timer
const selected=(id,yes)=>$(id).classList.toggle('selected',yes)
const label=n=>String(n+1).padStart(2,'0')
const bookPath=()=> 'books/'+encodeURIComponent(book.id)+'/chapters'
function toast(text) {
  $('toast').hidden=false
  $('toast').textContent=text
  clearTimeout(timer)
  timer=setTimeout(()=>$('toast').hidden=true,3200)
}
function message(text,retry) {
  $('annotation').close()
  $('noteBody').textContent=''
  article.hidden=true
  const el=$('message')
  el.hidden=false
  el.textContent=text
  if(retry) {
    const button=node('button','minor','重试')
    button.onclick=retry
    el.append(button)
  }
  updateControls()
}
function failure(err,retry) {
  const names={WR_ERR_AUTH_EXPIRED:'会话已过期，请重新登录',WR_ERR_NEED_PAY:'本章需要购买',WR_ERR_CAPTCHA_REQUIRED:'需要在微信读书完成验证',WR_ERR_HTTP:'网络连接失败或超时',WR_ERR_BOOK_SOLDOUT:'图书已下架'}
  message((names[err.name]||err.message)+' · '+err.name,retry)
}
function setTab(next) {
  if(next==='toc'&&!book){toast('请先选择一本书');return}
  tab=next
  selected('shelfTab',tab==='shelf')
  selected('tocTab',tab==='toc')
  $('search').value=''
  $('search').placeholder=tab==='toc'?'搜索章节':'搜索书名或作者'
  $('search').ariaLabel=$('search').placeholder
  $('refresh').title=tab==='toc'?'刷新目录':'刷新书架'
  $('refresh').ariaLabel=$('refresh').title
  renderList()
  const active=$('items').querySelector('.selected')
  if(active)active.scrollIntoView({block:'nearest'})
}
$('shelfTab').onclick=()=>setTab('shelf')
$('tocTab').onclick=()=>setTab('toc')
$('crumb').onclick=()=>{rail(true);setTab('toc')}
$('search').oninput=renderList
const colors=['#9e654c','#427583','#504c6c','#667957','#775361','#375d57']
function renderList(){
  const q=$('search').value.trim().toLowerCase()
  const list=$('items')
  const frag=document.createDocumentFragment()
  const shelf=tab==='shelf'
  const data=shelf?books:chapters
  data.forEach((item,i)=>{
    if(q&&!(item.title+' '+(item.author||'')).toLowerCase().includes(q))return
    const active=item===(shelf?book:chapter)
    const btn=node('button',(shelf?'book':'chapter')+(active?' selected':''))
    if(active)btn.setAttribute('aria-current','true')
    const title=item.title||(shelf?item.id:'第 '+(i+1)+' 章')
    btn.title=title
    if(shelf){
      const cover=node('span','cover')
      cover.style.setProperty('--cover',colors[i%colors.length])
      if(state.mode==='demo')cover.classList.add(item.id)
      cover.setAttribute('aria-hidden','true')
      cover.append(node('b','',Array.from(title).slice(0,6).join('')))
      if(item.hasCover){
        const image=node('img','')
        image.alt=''
        image.loading='lazy'
        image.onerror=()=>image.remove()
        image.src='/api/books/'+encodeURIComponent(item.id)+'/cover'
        cover.append(image)
      }
      const info=node('span','info')
      const note=(item.local?'已下载 · ':'')+(item.format||'未知格式').toUpperCase()+(item.progress?'  ·  '+item.progress+'%':'')
      info.append(node('b','',title),node('span','',item.author||'佚名'),node('small','',note))
      btn.append(cover,info)
      btn.onclick=()=>{if(!active)openBook(item);setTab('toc')}
    }else{
      btn.append(node('span','number',label(i)),node('span','',title))
      if(archive.has(item.uid))btn.append(node('small','cached end','已缓存'))
      if(item.paid)btn.append(node('small','end','付费'))
      btn.onclick=()=>{read(item);if(mobile.matches)rail(false)}
    }
    if(active){const mark=node('i','playing end');icon(mark,'playing');btn.append(mark)}
    frag.append(btn)
  })
  $('count').textContent=(q?'找到 ':'共 ')+frag.childElementCount+(shelf?' 本书':' 章')
  if(!frag.childElementCount)frag.append(node('p','',q?'没有匹配的结果':shelf?'书架为空':'暂无章节'))
  list.replaceChildren(frag)
}
async function loadShelf(refresh=false){
  const gen=++generation
  content=null
  message('正在同步书架…')
  try{
    const data=await api('shelf?mode='+shelfMode+(refresh?'&refresh=1':''))
    if(gen!==generation)return
    books=data.books
    const target=books.find(b=>b.id===book?.id)||(state.mode==='demo'?books[0]:null)
    if(!target){
      book=chapter=null;chapters=[]
      $('bookTitle').textContent='WeRead'
      $('chapterLabel').textContent='书架'
      setTab('shelf')
      rail(true)
      message(books.length?'从书架选择一本书，开始阅读':'书架为空')
      return
    }
    await openBook(target)
  }catch(err){if(gen===generation)failure(err,()=>loadShelf(true))}
}
async function openBook(target,refresh=false){
  const gen=++generation
  const uid=book?.id===target.id?chapter?.uid:null
  if(book?.id!==target.id)preview=meta=false
  book=target;chapters=[];chapter=content=null
  $('bookTitle').textContent=book.title
  $('chapterLabel').textContent='目录'
  renderList()
  message('正在加载目录…')
  try{
    const data=await api(bookPath()+(refresh?'?refresh=1':''))
    if(gen!==generation)return
    chapters=data.chapters
    const cached=archive.refresh()
    renderList()
    if(!chapters.length){message('暂无可用章节',()=>openBook(book,true));return}
    let next=chapters.find(ch=>ch.uid===(uid??book.progressUid))||chapters[0]
    if(state.networkOff && uid==null && !book.local){
      await cached
      if(gen!==generation)return
      if(!archive.has(next.uid))next=chapters.find(ch=>archive.has(ch.uid))||next
    }
    await read(next)
  }catch(err){if(gen===generation)failure(err,()=>openBook(book,true))}
}
async function read(target,keepPosition=false){
  if(!target)return
  const gen=++generation
  chapter=target
  content=null
  const idx=chapters.indexOf(chapter)
  $('chapterLabel').textContent=chapter.title
  renderList()
  if(tab==='toc')$('items').querySelector('.selected')?.scrollIntoView({block:'nearest'})
  if(!keepPosition)message('正在读取章节…')
  try{
    const data=await api(bookPath()+'/'+chapter.uid+'?preview='+Number(preview)+'&meta='+Number(meta))
    if(gen!==generation)return
    const scroll=keepPosition?viewport.scrollTop:0
    content=data
    data.bookID=book.id
    data.uid=target.uid
    if(book.version!==data.version || (!preview&&!meta&&data.origin==='online'&&archive.has(target.uid)))archive.refresh()
    book.version=data.version
    if(!preview&&!meta)book.local=!!data.local
    $('message').hidden=true
    article.hidden=false
    $('ordinal').textContent='第 '+label(idx)+' 章'
    document.querySelector('h1').textContent=chapter.title
    $('heading').classList.toggle('long',chapter.title.length>7||book.author.length>10)
    document.title=chapter.title+' · '+book.title+' – WeRead'
    const words=chapter.wordCount||data.text.length
    $('details').textContent=[book.author,words.toLocaleString()+' 字','约 '+Math.max(1,Math.ceil(words/450))+' 分钟',preview?'试读':'',origins[data.origin]].filter(Boolean).join('  ·  ')
    renderContent(data,chapter.title,prefs.images)
    $('raw').textContent=data.source??data.text
    showView(raw&&!!data.source)
    if(keepPosition)viewport.scrollTop=scroll
    updateControls()
  }catch(err){
    if(gen!==generation)return
    if(err.name==='CACHE_CORRUPT')archive.refresh()
    failure(err,()=>read(target))
  }
}
function showView(value){
  raw=value
  selected('source',raw)
  selected('reading',!raw)
  $('raw').hidden=!raw
  $('text').hidden=raw
  viewport.scrollTop=0
  progress()
}
const archive=downloads(api,toast,()=>{if(tab==='toc')renderList()})
function updateControls(){
  archive.update(book,state,chapter?.uid??null)
  const idx=chapters.indexOf(chapter)
  $('prev').disabled=idx<=0
  $('next').disabled=idx<0||idx>=chapters.length-1
  $('source').disabled=!content?.source
  $('reading').disabled=!content
  $('progress').disabled=!content
  pushInspector()
  progress()
}
$('reading').onclick=()=>showView(false)
$('source').onclick=()=>showView(true)
$('refresh').onclick=()=>tab==='shelf'?loadShelf(true):book&&openBook(book,true)
$('prev').onclick=()=>read(chapters[chapters.indexOf(chapter)-1])
$('next').onclick=()=>read(chapters[chapters.indexOf(chapter)+1])
function progress(){
  const max=viewport.scrollHeight-viewport.clientHeight
  const pct=max>0?Math.min(100,Math.max(0,Math.round(100*viewport.scrollTop/max))):content?100:0
  $('percent').value=pct+'%'
  $('progress').value=pct
  $('progress').style.setProperty('--at',pct+'%')
  $('progress').disabled=!content||max<=0
}
viewport.onscroll=progress
$('progress').oninput=()=>{viewport.scrollTop=$('progress').value*(viewport.scrollHeight-viewport.clientHeight)/100}
new ResizeObserver(progress).observe(article)

const prefs=JSON.parse(localStorage.getItem('wr-prefs')||'{}')
const settings=$('settings')
const imageButtons=settings.querySelectorAll('[data-images]')
if(!['all','inline','none'].includes(prefs.images))prefs.images='all'
for(const button of imageButtons)button.onclick=()=>apply({images:button.dataset.images})
function apply(patch){
  const prevMode=prefs.images
  Object.assign(prefs,patch)
  const {font='song',skin='paper',size=19,leading='wide'}=prefs
  const root=document.documentElement
  root.style.setProperty('--bodyfont',font==='song'?'var(--serif)':'-apple-system, "PingFang SC", sans-serif')
  root.style.setProperty('--font',size+'px')
  root.style.setProperty('--lineheight',leading==='wide'?2:1.65)
  root.dataset.skin=skin
  $('size').value=size
  $('smaller').disabled=size<=14
  $('bigger').disabled=size>=30
  for(const id of ['song','sans','paper','white','night','tight','wide'])selected(id,[font,skin,leading].includes(id))
  for(const button of imageButtons){
    const active=button.dataset.images===prefs.images
    button.classList.toggle('selected',active)
    button.setAttribute('aria-pressed',String(active))
  }
  if(prevMode!==prefs.images&&content?.elements){
    changeImages(content,chapter.title,prefs.images)
    pushInspector()
  }
  icon($('theme'),skin==='night'?'sun':'moon')
  localStorage.setItem('wr-prefs',JSON.stringify(prefs))
  progress()
}
apply({})
$('type').onclick=()=>settings.hidden=!settings.hidden
$('theme').onclick=()=>apply({skin:prefs.skin==='night'?'paper':'night'})
for(const id of ['song','sans'])$(id).onclick=()=>apply({font:id})
for(const id of ['tight','wide'])$(id).onclick=()=>apply({leading:id})
for(const id of ['paper','white','night'])$(id).onclick=()=>apply({skin:id})
$('smaller').onclick=()=>apply({size:(prefs.size||19)-1})
$('bigger').onclick=()=>apply({size:(prefs.size||19)+1})
document.addEventListener('click',e=>{if(!settings.contains(e.target)&&!$('type').contains(e.target))settings.hidden=true})
document.addEventListener('keydown',e=>{
  if($('annotation').open)return
  if(e.key==='Escape'){settings.hidden=true;debug(false);if(mobile.matches)rail(false)}
  if(e.target.matches('input')||$('login').open||e.altKey||e.ctrlKey||e.metaKey)return
  if(e.key==='ArrowLeft')$('prev').click()
  if(e.key==='ArrowRight')$('next').click()
})

function debug(open){
  $('debug').hidden=!open
  selected('inspect',open)
  if(open)$('debugFrame').src='/debug?panel=1'
  else $('debugFrame').removeAttribute('src')
}
$('inspect').onclick=()=>debug($('debug').hidden)
function pushInspector(){
  if(!$('debug').hidden)$('debugFrame').contentWindow.postMessage({book,chapter,shelfMode,preview,meta,local:!!content?.local,origin:content?.origin,images:content?.images,imageMode:prefs.images,footnotes:content?.elements?.filter(e=>e.type==='footnote').length},location.origin)
}
window.addEventListener('message',e=>{
  if(e.origin!==location.origin||e.source!==$('debugFrame').contentWindow)return
  switch(e.data){
    case 'ready':pushInspector();break
    case 'close':debug(false);break
    case 'full':case 'batch':shelfMode=e.data;loadShelf(true);break
    case 'preview':preview=!preview;read(chapter);break
    case 'meta':meta=!meta;read(chapter);break
    case 'reload':read(chapter);break
  }
})

const dialog=$('login')
const loginFailures={wr_auth_start_qr:'获取二维码失败',wr_auth_poll_qr:'查询扫码状态失败',wr_auth_login:'确认登录失败'}
const phases={idle:'登录后可同步你的书架',starting:'正在获取二维码…',waiting:'请用微信扫描二维码',scanned:'已扫码，请在手机上确认',confirmed:'正在登录…',expired:'二维码已过期',canceled:'已取消登录',error:'登录失败'}
function updateSession(next){
  const change=state?.mode!==next.mode||state?.loggedIn!==next.loggedIn
  const toggle=!change && state.networkOff!==next.networkOff
  const previous=state?.download
  state=next
  const job=next.download
  if(!change && job?.kind==='epub' && job.state==='ready' && (previous?.state!=='ready'||previous.bookId!==job.bookId||previous.kind!==job.kind)){
    const saved=books.find(b=>b.id===job.bookId)
    if(saved){
      saved.local=true
      renderList()
      if(saved===book && content && !preview && !meta)read(chapter,true)
    }
    toast('《'+job.title+'》已保存为 EPUB')
  }
  archive.update(change?null:book,state,chapter?.uid??null)
  if(!change && job?.kind==='cache' && job.bookId===book?.id && job.state!=='running' &&
      (previous?.state!==job.state || previous?.kind!==job.kind || previous?.bookId!==job.bookId)){
    const gen=generation
    archive.refresh().then(()=>{
      if(gen===generation && chapter && archive.has(chapter.uid) && !preview && !meta &&
          !book.local && content?.origin!=='cache')read(chapter,true)
    })
    if(job.state==='ready')toast('《'+job.title+'》已缓存 '+job.done+' 章')
  }
  if(toggle && chapter && next.networkOff)read(chapter,true)
  $('user').textContent=state.user||'未登录'
  $('mode').textContent=state.networkOff?'模拟断网 · 仅本地':state.mode==='demo'?'示例书架 · 仅本机':'微信读书'
  $('accountAction').hidden=state.offline
  $('refresh').disabled=state.networkOff
  $('accountAction').textContent=state.mode==='demo'?'扫码登录':'退出登录'
  if(state.loggedIn){
    dialog.close()
    $('qr').removeAttribute('src')
    if(change){
      books=[];book=chapter=content=null;chapters=[];preview=meta=raw=false
      setTab('shelf')
      loadShelf()
    }
    return
  }
  if(change){
    ++generation
    books=[];chapters=[];book=chapter=content=null
    $('bookTitle').textContent='WeRead';$('chapterLabel').textContent=''
    $('text').replaceChildren();$('raw').textContent=''
    $('details').textContent=document.querySelector('h1').textContent=''
    document.title='WeRead · 本地阅读器'
    setTab('shelf')
    message('请先登录')
  }
  if(!dialog.open)dialog.showModal()
  const active=['starting','waiting','scanned','confirmed'].includes(state.phase)
  const showQR=['waiting','scanned'].includes(state.phase)
  const status=loginFailures[state.failedAt]||phases[state.phase]
  const details=state.error?.name==='WR_ERR_JSON'?'无法解析服务端响应':state.error?.message
  $('loginState').textContent=status+(details?' · '+details:'')
  $('qr').hidden=!showQR
  if(showQR&&!$('qr').hasAttribute('src'))$('qr').src='/api/auth/qr?t='+Date.now()
  if(!showQR)$('qr').removeAttribute('src')
  $('start').hidden=$('demo').hidden=active
  $('cancel').hidden=!active
}
async function auth(verb){
  try{
    await api('auth/'+verb,'POST')
    updateSession(await api('status'))
  }catch(err){if(dialog.open)$('loginState').textContent=err.message;else toast(err.message)}
}
$('accountAction').onclick=()=>{
  if(state.mode==='demo')auth('start')
  else if(state.download?.state==='running')toast('请先暂停或取消下载任务')
  else if(confirm('退出登录并清除本机阅读器保存的会话？'))auth('logout')
}
$('start').onclick=()=>auth('start')
$('cancel').onclick=()=>auth('cancel')
$('demo').onclick=()=>auth('demo')
dialog.oncancel=e=>{e.preventDefault();if(!$('cancel').hidden)auth('cancel');else auth('demo')}
const events=new EventSource('/api/events')
events.onmessage=e=>updateSession(JSON.parse(e.data))
events.onerror=()=>toast('本地服务连接中断，正在重连…')

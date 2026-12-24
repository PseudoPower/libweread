import { $ } from '/shared/dom.js'

const errors = {
  WR_ERR_CRYPTO:'本章有加密保护，无法导出整书。',
  WR_ERR_NEED_PAY:'本章需要购买，下载已停止。',
  WR_ERR_ARCHIVE:'章节内容或图片不完整，未保存文件。',
  WR_ERR_BOOK_VERSION:'书籍版本已更新，请刷新书架和目录后重试。',
  WR_ERR_STORAGE:'本地写入失败，请检查可用空间。',
  WR_ERR_HTTP:'网络请求失败，请稍后重试。'
}

export function downloads(api, toast, onChange) {
  const button = $('archive'), panel = $('downloads')
  const start = $('downloadStart'), cancel = $('downloadCancel'), save = $('saveEPUB')
  const meter = $('downloadProgress'), info = $('downloadInfo')
  const one = $('oneChapter'), cache = $('cacheStart'), network = $('toggleNetwork')
  let current, active, session, saved, currentUID, requestID = 0
  let uids = new Set()
  const cachePath = id => 'books/' + encodeURIComponent(id) + '/offline'
  async function refresh() {
    if (!current || !['epub','txt'].includes(current.format)) return
    const id = ++requestID
    try {
      const data = await api(cachePath(current.id))
      if (id !== requestID) return
      saved = data
      uids = new Set(data.uids)
      update(current, session)
      onChange()
    } catch (err) { if (id === requestID) toast(err.message) }
  }
  const path = id => 'books/' + encodeURIComponent(id) + '/epub'
  function open(show) {
    panel.hidden = !show
    button.setAttribute('aria-expanded', String(show))
  }
  button.onclick = () => { if (panel.hidden) refresh(); open(panel.hidden) }
  document.addEventListener('click', e => {
    if (!panel.contains(e.target) && !button.contains(e.target)) open(false)
  })
  document.addEventListener('keydown', e => {
    if (e.key === 'Escape' && !panel.hidden) { open(false); button.focus() }
  })
  async function run(control, route, method) {
    control.disabled = true
    try { await api(route, method) }
    catch (error) { toast(error.message) }
    finally { control.disabled = false; update(current, session) }
  }
  start.onclick = () => run(start, path(current.id), 'POST')
  one.onclick = () => run(one, cachePath(current.id) + '?uid=' + currentUID, 'POST')
  cache.onclick = () => run(cache, cachePath(current.id), 'POST')
  cancel.onclick = () => run(cancel, (active.kind === 'cache' ? cachePath : path)(active.bookId) + '/task', 'DELETE')
  network.onclick = () => run(network, 'debug/network?offline=' + Number(!session.networkOff), 'POST')

  function update(book, state, uid = currentUID) {
    currentUID = uid
    const job = state?.download
    if (current !== book) {
      saved = null
      uids = new Set()
      requestID++
    }
    if (job?.kind === 'cache' && job.bookId === book?.id && job.state === 'running'
        && job.done > (active?.done || 0) && !uids.has(job.uid)) {
      uids.add(job.uid)
      onChange()
    }
    active = job
    current = book
    session = state
    const busy = job?.state === 'running'
    button.hidden = !busy && !['epub','txt'].includes(book?.format)
    if (button.hidden) { open(false); return }
    const off = !!state?.networkOff
    const own = job?.kind === 'epub' && job.bookId === book?.id
    const ownCache = job?.kind === 'cache' && job.bookId === book?.id && (!job.version || job.version === book.version)
    const progress = ownCache && (job.state === 'running' || !saved || job.state === 'failed' && saved.state !== 'failed') ? job : saved
    const done = progress?.done || 0
    const total = progress?.total || book?.chapterSize || 0
    network.textContent = off ? '恢复联网' : '模拟断网'
    network.setAttribute('aria-pressed', String(off))
    $('networkState').textContent = off ? '已断网 · 仅读取本地' : '允许联网'
    start.disabled = cache.disabled = off
    one.hidden = currentUID == null
    one.disabled = off || uids.has(currentUID)
    one.textContent = uids.has(currentUID) ? '本章已缓存' : '缓存本章'
    $('cacheSection').hidden = $('epubTitle').hidden = busy
    $('downloadType').textContent = busy ? (job.kind === 'cache' ? '按章缓存' : 'EPUB') : ''
    $('cacheCount').textContent = total ? done + ' / ' + total + ' 章' : ''
    const failed = progress?.state === 'failed'
    const complete = progress?.state === 'ready'
    cache.textContent = failed ? '重试未完成章节' : complete ? '校验并补全' : done ? '继续缓存' : '缓存全书'
    cache.classList.toggle('minor', complete)
    $('cacheInfo').textContent = failed
      ? (progress.error?.name === 'WR_ERR_CRYPTO' ? '本章有加密保护，无法保存到本地。' : errors[progress.error?.name] || progress.error?.message || '缓存中断。')
      : complete ? '全部章节和插图已保存，可断网阅读。'
      : done ? '已缓存的章节可离线阅读。续传时会跳过校验通过的章节。'
      : '逐章保存正文和插图。可随时暂停，之后从未完成的章节继续。'
    const local = !!book?.local
    const label = busy ? (job.total ? job.done + ' / ' + job.total : '准备中') : off ? '已断网' : local ? '已下载' : done ? '已缓存 ' + done + '/' + total : '下载管理'
    $('archiveLabel').textContent = label
    button.setAttribute('aria-label', busy ? '查看下载进度' : '下载管理')
    button.title = button.getAttribute('aria-label')
    button.classList.toggle('saved', local || busy || !!done || off)
    $('downloadTitle').textContent = busy ? job.title || book?.title : book.title
    meter.hidden = cancel.hidden = !busy
    start.hidden = busy
    save.hidden = busy || !local
    if (busy) {
      cancel.textContent = job.kind === 'cache' ? '暂停缓存' : '取消下载'
      info.textContent = job.total ? '已完成 ' + job.done + ' / ' + job.total + ' 章' : '正在准备目录…'
      meter.max = job.total || 1
      if (job.total) meter.value = job.done
      else meter.removeAttribute('value')
      return
    }
    start.textContent = local ? '重新下载' : '开始下载'
    start.classList.toggle('minor', local)
    if (local) save.href = '/api/' + path(book.id)
    else save.removeAttribute('href')
    if (own && job.state === 'failed') {
      const detail = errors[job.error?.name] || job.error?.message || '请稍后重试。'
      const where = job.total && job.done < job.total ? '第 ' + (job.done + 1) + ' 章下载失败。' : '下载失败。'
      info.textContent = where + detail + (local ? '原文件已保留。' : '')
    } else if (own && job.state === 'canceled') {
      info.textContent = local ? '已取消，原文件已保留。' : '已取消下载。'
    } else if (local) {
      const size = own && job.bytes ? ' · ' + (job.bytes >= 1048576 ? (job.bytes/1048576).toFixed(1)+' MB' : Math.ceil(job.bytes/1024)+' KB') : ''
      info.textContent = '已保存到本机' + size + '。阅读时优先打开本地 EPUB。'
    } else {
      info.textContent = '将整书另存为 EPUB。两种下载方式均需服务端提供完整的未加密内容。'
    }
  }
  return {update, refresh, has: uid => uids.has(uid)}
}

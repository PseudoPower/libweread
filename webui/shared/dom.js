export const $ = id => document.getElementById(id)

export function node(tag,cls='',text) {
  const el = document.createElement(tag)
  el.className = cls
  if(text!=null) el.textContent=text
  return el
}

export const origins = {epub:'本地 EPUB', cache:'章节缓存', online:'在线读取'}

export function imageURL(bookID, uid, image) {
  const book = '/api/books/' + encodeURIComponent(bookID)
  const base = image.source === 'epub' ? book + '/epub/images/'
    : image.source === 'offline' ? book + '/offline/' + uid + '/images/' : '/api/images/'
  return base + encodeURIComponent(image.key)
}

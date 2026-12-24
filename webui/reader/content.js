import { $, node, imageURL } from '/shared/dom.js'

const text = $('text'), viewport = $('viewport'), dialog = $('annotation')
$('closeNote').onclick = () => dialog.close()
dialog.onclick = event => {
  if (event.target !== dialog) return
  const r = dialog.getBoundingClientRect()
  if (event.clientX < r.left || event.clientX > r.right ||
      event.clientY < r.top || event.clientY > r.bottom) dialog.close()
}

function footnote(note, number) {
  const button = node('button', 'footnote', '注')
  button.setAttribute('aria-label', '查看注释 ' + number)
  button.setAttribute('aria-haspopup', 'dialog')
  button.onclick = () => {
    $('noteBody').textContent = note?.trim() || '这条注释没有提供文字。'
    dialog.showModal()
    $('noteBody').scrollTop = 0
  }
  return button
}

// Read a single size hint, keeping the intrinsic aspect ratio. Never apply book CSS.
function size(value) {
  const match = /^(\d+(?:\.\d+)?|\.\d+)(px|em|%)?$/i.exec(value?.trim())
  if (!match || !(Number(match[1]) > 0)) return ''
  return match[1] + (match[2] || 'px')
}

function picture(data, element) {
  const resource = data.images?.[element.imageIndex]
  const inline = element.type === 'inlineImage'
  const {key, alt} = resource || {}
  const container = inline ? node('span', 'glyph') : node('figure', 'illustration')
  function unavailable() {
    if (inline) container.textContent = alt || '□'
    else container.replaceChildren(node('figcaption', '', alt || '插图暂不可用'))
  }
  if (!key) {
    unavailable()
    return container
  }
  const img = node('img')
  img.alt = alt || (inline ? '' : '书中插图')
  img.loading = 'lazy'
  img.onerror = unavailable
  const width = size(element.width), height = size(element.height)
  if (inline && height && !height.endsWith('%')) img.style.height = height
  else if (width) img.style.width = width
  img.src = imageURL(data.bookID, data.uid, resource)
  container.append(img)
  return container
}

export function renderContent(data, title, mode) {
  const fragment = document.createDocumentFragment()
  if (!data.elements?.length) {
    const lines = data.text.trim().split(/\n+/)
    if (lines.length > 1 && lines[0].trim() === title) lines.shift()
    for (const line of lines) if (line.trim()) fragment.append(node('p', '', line.trim()))
    text.replaceChildren(fragment)
    return
  }

  // The cleaner reports byte ranges into the complete UTF-8 text stream.
  const bytes = new TextEncoder().encode(data.text)
  const utf8 = new TextDecoder()
  let block, notes = 0
  for (const [index, e] of data.elements.entries()) {
    switch (e.type) {
      case 'heading':
      case 'paragraphBegin':
        block = node(e.type === 'heading' ? 'h' + Math.max(2, Math.min(6, e.level)) : 'p')
        block.dataset.block = index
        break
      case 'paragraphEnd': {
        const label = block.textContent.trim()
        const duplicate = !fragment.childElementCount && label === title &&
          !block.childElementCount && index < data.elements.length - 1
        if (!duplicate && (label || block.querySelector('.glyph,.footnote'))) fragment.append(block)
        block = null
        break
      }
      case 'text':
        block.append(utf8.decode(bytes.subarray(e.offset, e.offset + e.length)))
        break
      case 'lineBreak':
        block.append(node('br'))
        break
      case 'footnote':
        block.append(footnote(e.note, ++notes))
        break
      case 'inlineImage':
        if (mode !== 'none') block.append(picture(data, e))
        break
      case 'image':
        if (mode === 'all') fragment.append(picture(data, e))
        break
    }
  }
  text.replaceChildren(fragment)
}

// Anchor a visible paragraph, including when a newly enabled illustration loads
// above it later. Stop compensating as soon as the reader scrolls away.
export function changeImages(data, title, mode) {
  const {top, bottom} = viewport.getBoundingClientRect()
  let anchor, y
  if (!text.hidden && viewport.scrollTop > 0) {
    for (const el of text.querySelectorAll('[data-block]')) {
      const r = el.getBoundingClientRect()
      if (r.top >= bottom) break
      if (r.bottom > top && el.textContent.trim()) {
        anchor = el.dataset.block
        y = r.top
        break
      }
    }
  }
  renderContent(data, title, mode)
  if (!anchor) return
  const target = text.querySelector('[data-block="' + anchor + '"]')
  if (!target) return
  let lastScroll = viewport.scrollTop
  function restore() {
    if (!target.isConnected || text.hidden || Math.abs(viewport.scrollTop - lastScroll) > 1) return
    viewport.scrollTop += target.getBoundingClientRect().top - y
    lastScroll = viewport.scrollTop
  }
  restore()
  for (const img of text.querySelectorAll('img')) {
    if (target.compareDocumentPosition(img) & Node.DOCUMENT_POSITION_FOLLOWING) break
    if (img.complete) continue
    img.addEventListener('load', restore, {once:true})
    img.addEventListener('error', restore, {once:true})
  }
}

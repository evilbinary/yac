import { createElement } from 'react'
import { createRoot } from 'react-dom/client'

const container = document.getElementById('app')
console.log('DBG container', container.id, container.childNodes.length)

const root = createRoot(container)
const ir = root._internalRoot
console.log('DBG root', typeof root, typeof ir, typeof root.render)

const el = createElement('h1', null, 'Hello world')
console.log('DBG element', typeof el, el && String(el.$$typeof), el && el.type)

try {
  root.render(el)
} catch (e) {
  console.log('DBG render threw', e.message)
}

const ms = ir.current.memoizedState
console.log('DBG ms', typeof ms, ms ? typeof ms.element : 0, ms && ms.element ? ms.element.type : 0)
const ch = ir.current.child
console.log('DBG tree', typeof ch, ch ? ch.tag : 0, ir.current.flags, ir.current.subtreeFlags)

setTimeout(() => {
  const ms2 = ir.current.memoizedState
  const ch2 = ir.current.child
  console.log('DBG later', container.childNodes.length, typeof ch2, ch2 ? ch2.tag : 0,
    ms2 ? typeof ms2.element : 0, ms2 && ms2.element ? ms2.element.type : 0,
    ir.current.flags, ir.current.subtreeFlags)
}, 0)

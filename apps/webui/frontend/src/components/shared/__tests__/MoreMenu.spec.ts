import { describe, it, expect, afterEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { defineComponent, h, nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import MoreMenu, { type MoreMenuItem } from '../MoreMenu.vue'

// 共享「更多」菜单（#931）：无障碍语义沿用侧栏用户菜单（#206）：
// role=menu / menuitem、aria-haspopup / aria-expanded、键盘（Enter/Space/方向键/Esc）、
// 点击外部关闭、Esc/选择后焦点归还触发按钮、禁用项展示原因且不可触发。

const ITEMS: MoreMenuItem[] = [
  { key: 'change_password', label: '修改密码', title: '修改交易登录密码或资金密码' },
  { key: 'transfer', label: '出入金', disabled: true, title: '账户未就绪（未登录或离线）' },
  { key: 'remove', label: '删除账户', danger: true },
]

let wrapper: VueWrapper | null = null

function mountMenu(props: Record<string, unknown> = {}) {
  wrapper = mount(MoreMenu, {
    props: { items: ITEMS, ...props },
    attachTo: document.body,
  })
  return wrapper
}

function trigger(w: VueWrapper) {
  return w.find('[data-test="more-menu-trigger"]')
}

function menu(w: VueWrapper) {
  return w.find('[role="menu"]')
}

function itemByTest(w: VueWrapper, key: string) {
  return w.find(`[data-test="more-menu-item-${key}"]`)
}

afterEach(() => {
  wrapper?.unmount()
  wrapper = null
  document.body.innerHTML = ''
  vi.restoreAllMocks()
  Object.defineProperty(window, 'innerWidth', { value: 1024, configurable: true, writable: true })
  Object.defineProperty(window, 'innerHeight', { value: 768, configurable: true, writable: true })
})

describe('MoreMenu 触发器与菜单语义', () => {
  it('初始只渲染触发按钮：aria-haspopup=menu、aria-expanded=false、aria-label 可访问名', () => {
    const w = mountMenu()
    const btn = trigger(w)
    expect(btn.exists()).toBe(true)
    expect(btn.element.tagName).toBe('BUTTON')
    expect(btn.attributes('type')).toBe('button')
    expect(btn.attributes('aria-haspopup')).toBe('menu')
    expect(btn.attributes('aria-expanded')).toBe('false')
    expect(btn.attributes('aria-label')).toBe('更多操作')
    expect(menu(w).exists()).toBe(false)
  })

  it('点击打开：aria-expanded=true；容器 role=menu；菜单项为原生 button[role=menuitem]', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')

    expect(trigger(w).attributes('aria-expanded')).toBe('true')
    const m = menu(w)
    expect(m.exists()).toBe(true)
    expect(m.attributes('aria-label')).toBe('更多操作')
    const items = m.findAll('[role="menuitem"]')
    expect(items).toHaveLength(3)
    for (const item of items) {
      expect(item.element.tagName).toBe('BUTTON')
      expect(item.attributes('type')).toBe('button')
    }
    expect(items[0].text()).toBe('修改密码')
    // 禁用项仍展示（供用户看到原因）：原生 disabled + aria-disabled + title
    expect(items[1].attributes('disabled')).toBeDefined()
    expect(items[1].attributes('aria-disabled')).toBe('true')
    expect(items[1].attributes('title')).toContain('未就绪')
    // danger 项沿用菜单危险色语义
    expect(items[2].classes()).toContain('ds-menu__item--danger')
    expect(items[0].attributes('title')).toContain('交易登录密码')
  })

  it('自定义 triggerTestId / ariaLabel / triggerTitle / menuAriaLabel 生效', async () => {
    const w = mountMenu({
      triggerTestId: 'custom-more',
      ariaLabel: '更多操作：主账户',
      triggerTitle: '更多动作',
      menuAriaLabel: '主账户的更多操作',
    })
    const btn = w.find('[data-test="custom-more"]')
    expect(btn.exists()).toBe(true)
    expect(btn.attributes('aria-label')).toBe('更多操作：主账户')
    expect(btn.attributes('title')).toBe('更多动作')
    await btn.trigger('click')
    expect(menu(w).attributes('aria-label')).toBe('主账户的更多操作')
  })

  it('选择可用项：emit select(key)、收起菜单并把焦点还给触发按钮', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    const item = itemByTest(w, 'change_password')
    await item.trigger('click')

    expect(w.emitted('select')).toEqual([['change_password']])
    expect(menu(w).exists()).toBe(false)
    expect(trigger(w).attributes('aria-expanded')).toBe('false')
    expect(document.activeElement).toBe(trigger(w).element)
  })

  it('点击禁用项：不 emit、不关闭菜单', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    await itemByTest(w, 'transfer').trigger('click')

    expect(w.emitted('select')).toBeUndefined()
    expect(menu(w).exists()).toBe(true)
  })
})

describe('MoreMenu 键盘、Esc、点击外部', () => {
  it('ArrowDown 从触发按钮打开并聚焦第一个可用项；ArrowDown/ArrowUp 跳过禁用项并循环', async () => {
    const w = mountMenu()
    await trigger(w).trigger('keydown', { key: 'ArrowDown' })
    await flushPromises()

    expect(menu(w).exists()).toBe(true)
    expect(document.activeElement).toBe(itemByTest(w, 'change_password').element)

    await itemByTest(w, 'change_password').trigger('keydown', { key: 'ArrowDown' })
    // 跳过禁用项 transfer
    expect(document.activeElement).toBe(itemByTest(w, 'remove').element)

    await itemByTest(w, 'remove').trigger('keydown', { key: 'ArrowDown' })
    expect(document.activeElement).toBe(itemByTest(w, 'change_password').element)

    await itemByTest(w, 'change_password').trigger('keydown', { key: 'ArrowUp' })
    expect(document.activeElement).toBe(itemByTest(w, 'remove').element)
  })

  it('ArrowUp 从触发按钮打开并聚焦最后一个可用项；Home/End 跳到首尾', async () => {
    const w = mountMenu()
    await trigger(w).trigger('keydown', { key: 'ArrowUp' })
    await flushPromises()
    expect(document.activeElement).toBe(itemByTest(w, 'remove').element)

    await itemByTest(w, 'remove').trigger('keydown', { key: 'Home' })
    expect(document.activeElement).toBe(itemByTest(w, 'change_password').element)
    await itemByTest(w, 'change_password').trigger('keydown', { key: 'End' })
    expect(document.activeElement).toBe(itemByTest(w, 'remove').element)
  })

  it('菜单项上按 Esc：关闭菜单并把焦点还给触发按钮', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    const first = itemByTest(w, 'change_password')
    ;(first.element as HTMLElement).focus()
    await first.trigger('keydown', { key: 'Escape' })

    expect(menu(w).exists()).toBe(false)
    expect(trigger(w).attributes('aria-expanded')).toBe('false')
    expect(document.activeElement).toBe(trigger(w).element)
  })

  it('焦点在触发按钮时按 Esc：同样关闭并保持焦点在触发按钮', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    ;(trigger(w).element as HTMLElement).focus()
    await trigger(w).trigger('keydown', { key: 'Escape' })

    expect(menu(w).exists()).toBe(false)
    expect(document.activeElement).toBe(trigger(w).element)
  })

  it('焦点不在菜单内时 document 上的 Esc 不关闭菜单（不与其它浮层抢 Esc）', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    const outside = document.createElement('button')
    document.body.appendChild(outside)
    outside.focus()

    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await nextTick()

    expect(menu(w).exists()).toBe(true)
  })

  it('点击外部关闭菜单；点击菜单内部不关闭', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    expect(menu(w).exists()).toBe(true)

    // 菜单容器自身（非菜单项）点击不关闭
    await menu(w).trigger('click')
    expect(menu(w).exists()).toBe(true)

    const outside = document.createElement('div')
    document.body.appendChild(outside)
    outside.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    await nextTick()
    expect(menu(w).exists()).toBe(false)
  })

  it('多实例互斥：先开 A 再点 B 触发器 → A 关闭、仅 B 打开；B 菜单项与外部点击行为保持', async () => {
    const onA = vi.fn()
    const onB = vi.fn()
    const Host = defineComponent({
      setup: () => () => h('div', [
        h(MoreMenu, {
          items: ITEMS,
          triggerTestId: 'more-a',
          ariaLabel: '更多 A',
          onSelect: onA,
        }),
        h(MoreMenu, {
          items: ITEMS,
          triggerTestId: 'more-b',
          ariaLabel: '更多 B',
          onSelect: onB,
        }),
      ]),
    })
    wrapper = mount(Host, { attachTo: document.body })
    const triggerA = () => wrapper!.find('[data-test="more-a"]')
    const triggerB = () => wrapper!.find('[data-test="more-b"]')

    // 打开 A：仅 A 的菜单存在
    await triggerA().trigger('click')
    expect(triggerA().attributes('aria-expanded')).toBe('true')
    expect(triggerB().attributes('aria-expanded')).toBe('false')
    expect(wrapper.findAll('[role="menu"]')).toHaveLength(1)
    expect(triggerA().element.parentElement!.querySelector('[role="menu"]')).not.toBeNull()

    // 点 B 触发器（@click.stop 阻止冒泡）：旧冒泡监听不会关 A，导致双菜单并存；
    // 修复后旧菜单先关闭，仅 B 打开
    await triggerB().trigger('click')
    expect(triggerA().attributes('aria-expanded')).toBe('false')
    expect(triggerB().attributes('aria-expanded')).toBe('true')
    expect(wrapper.findAll('[role="menu"]')).toHaveLength(1)
    expect(triggerA().element.parentElement!.querySelector('[role="menu"]')).toBeNull()
    expect(triggerB().element.parentElement!.querySelector('[role="menu"]')).not.toBeNull()

    // 点击 B 菜单项：只因 B 的选择触发 onB、菜单关闭、焦点回到 B 触发器
    await wrapper.find('[data-test="more-menu-item-change_password"]').trigger('click')
    expect(onB).toHaveBeenCalledWith('change_password')
    expect(onA).not.toHaveBeenCalled()
    expect(wrapper.findAll('[role="menu"]')).toHaveLength(0)
    expect(triggerB().attributes('aria-expanded')).toBe('false')
    expect(document.activeElement).toBe(triggerB().element)

    // 打开 A 后点击外部：A 仍按「点击外部关闭」收起
    await triggerA().trigger('click')
    expect(triggerA().attributes('aria-expanded')).toBe('true')
    document.body.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    await nextTick()
    expect(triggerA().attributes('aria-expanded')).toBe('false')
    expect(wrapper.findAll('[role="menu"]')).toHaveLength(0)
  })

  it('菜单项上按 Tab 收起菜单（不 preventDefault，让焦点自然移动）', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    const first = itemByTest(w, 'change_password')
    ;(first.element as HTMLElement).focus()
    const event = new KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true })
    first.element.dispatchEvent(event)
    await nextTick()

    expect(event.defaultPrevented).toBe(false)
    expect(menu(w).exists()).toBe(false)
  })

  it('全部菜单项禁用时方向键不抛错、菜单保持打开', async () => {
    const w = mountMenu({
      items: [{ key: 'only', label: '不可用', disabled: true, title: '原因' }],
    })
    await trigger(w).trigger('keydown', { key: 'ArrowDown' })
    await flushPromises()
    expect(menu(w).exists()).toBe(true)
    expect(trigger(w).attributes('aria-expanded')).toBe('true')
  })
})

// ===== #1380 增强：图标、分隔线、靠底边翻转 / 视口夹紧、焦点归还、无障碍 =====

const RICH_ITEMS: MoreMenuItem[] = [
  { key: 'rename', label: '重命名', icon: 'Edit-2', title: '重命名文件' },
  { key: 'download', label: '下载', icon: 'download' },
  { key: 'delete', label: '删除', icon: 'Delete', danger: true, separatorBefore: true },
]

function rectOf(left: number, top: number, width: number, height: number): DOMRect {
  return {
    x: left,
    y: top,
    left,
    top,
    width,
    height,
    right: left + width,
    bottom: top + height,
    toJSON: () => ({}),
  } as DOMRect
}

function setViewport(width: number, height: number): void {
  Object.defineProperty(window, 'innerWidth', { value: width, configurable: true, writable: true })
  Object.defineProperty(window, 'innerHeight', { value: height, configurable: true, writable: true })
}

/** 模拟布局：菜单固定 160×menuHeight，触发器由可变 triggerRect 控制 */
function mockMenuGeometry(
  triggerRect: () => DOMRect,
  menuSize: { width: number; height: number },
): void {
  vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockImplementation(function (this: HTMLElement) {
    if (this.matches('[role="menu"]')) return rectOf(0, 0, menuSize.width, menuSize.height)
    if (this.matches('.more-menu__trigger')) return triggerRect()
    return rectOf(0, 0, 0, 0)
  })
}

describe('MoreMenu #1380 图标、分隔线与无障碍', () => {
  it('菜单项图标渲染共享 Icon（14px）并 aria-hidden；分隔线 role=separator 不是 menuitem 也不可聚焦', async () => {
    const w = mountMenu({ items: RICH_ITEMS })
    await trigger(w).trigger('click')
    const items = menu(w).findAll('[role="menuitem"]')
    expect(items).toHaveLength(3)
    expect(items.map(i => i.text())).toEqual(['重命名', '下载', '删除'])

    const rename = itemByTest(w, 'rename')
    const iconWrap = rename.find('.more-menu__item-icon')
    expect(iconWrap.exists()).toBe(true)
    expect(iconWrap.attributes('aria-hidden')).toBe('true')
    const iconEl = iconWrap.find('.icon')
    expect(iconEl.exists()).toBe(true)
    expect(String(iconEl.attributes('style'))).toContain('Edit-2')

    const separators = menu(w).findAll('[role="separator"]')
    expect(separators).toHaveLength(1)
    expect(separators[0].element.tagName).toBe('DIV')
    expect(separators[0].attributes('role')).toBe('separator')
    expect((separators[0].element as HTMLElement).tabIndex).toBe(-1)
    expect(menu(w).findAll('[role="menuitem"]')).toHaveLength(3)
  })

  it('首项 mark separatorBefore 时不会在菜单顶部渲染多余分隔线', async () => {
    const w = mountMenu({
      items: [{ key: 'first', label: '首项', separatorBefore: true }, { key: 'second', label: '次项' }],
    })
    await trigger(w).trigger('click')
    expect(menu(w).findAll('[role="separator"]')).toHaveLength(0)
    expect(menu(w).findAll('[role="menuitem"]')).toHaveLength(2)
  })

  it('方向键跳过禁用项与分隔线：ArrowDown 从首项落到下一个可用项并循环，Home/End 到可用首尾', async () => {
    const w = mountMenu({
      items: [
        { key: 'first', label: '一' },
        { key: 'disabled', label: '禁用', disabled: true, title: '原因' },
        { key: 'second', label: '二', separatorBefore: true },
        { key: 'third', label: '三' },
      ],
    })
    await trigger(w).trigger('keydown', { key: 'ArrowDown' })
    await flushPromises()
    expect(document.activeElement).toBe(itemByTest(w, 'first').element)
    await itemByTest(w, 'first').trigger('keydown', { key: 'ArrowDown' })
    expect(document.activeElement).toBe(itemByTest(w, 'second').element)
    await itemByTest(w, 'second').trigger('keydown', { key: 'ArrowDown' })
    expect(document.activeElement).toBe(itemByTest(w, 'third').element)
    await itemByTest(w, 'third').trigger('keydown', { key: 'ArrowDown' })
    expect(document.activeElement).toBe(itemByTest(w, 'first').element)
    await itemByTest(w, 'first').trigger('keydown', { key: 'End' })
    expect(document.activeElement).toBe(itemByTest(w, 'third').element)
    await itemByTest(w, 'third').trigger('keydown', { key: 'Home' })
    expect(document.activeElement).toBe(itemByTest(w, 'first').element)
  })

  it('触发按钮 aria-controls 指向菜单 id；菜单有对应 id 与可访问名；图标 aria-hidden', async () => {
    const w = mountMenu({ items: RICH_ITEMS, menuAriaLabel: '文件操作' })
    const controls = trigger(w).attributes('aria-controls')
    expect(controls, '触发按钮应声明 aria-controls').toBeTruthy()
    await trigger(w).trigger('click')
    const m = menu(w)
    expect(m.attributes('id')).toBe(controls)
    expect(m.attributes('aria-label')).toBe('文件操作')
    expect(w.find('[data-test="more-menu-item-rename"] .more-menu__item-icon').attributes('aria-hidden'))
      .toBe('true')
  })
})

describe('MoreMenu #1380 定位：靠底边向上翻转与视口夹紧', () => {
  it('默认位于触发器下方、按触发按钮右缘对齐', async () => {
    setViewport(400, 600)
    const w = mountMenu({ items: RICH_ITEMS })
    mockMenuGeometry(() => rectOf(300, 100, 24, 24), { width: 160, height: 80 })
    await trigger(w).trigger('click')
    await flushPromises()
    const el = menu(w).element as HTMLElement
    expect(el.style.top).toBe('128px')
    expect(el.style.left).toBe('164px')
  })

  it('水平夹在视口内（8px 边距）：左溢夹到 8px，右溢夹到视口右缘 − 8px − 菜单宽', async () => {
    setViewport(400, 600)
    const w = mountMenu({ items: RICH_ITEMS })
    let triggerRect = rectOf(10, 100, 24, 24)
    mockMenuGeometry(() => triggerRect, { width: 160, height: 80 })
    await trigger(w).trigger('click')
    await flushPromises()
    expect((menu(w).element as HTMLElement).style.left).toBe('8px')

    triggerRect = rectOf(380, 100, 24, 24)
    window.dispatchEvent(new Event('resize'))
    await nextTick()
    expect((menu(w).element as HTMLElement).style.left).toBe('232px')
  })

  it('靠底边时向上翻转：下方放不下且上方空间足够 → 顶端 = 触发按钮 top − 间距 − 菜单高', async () => {
    setViewport(400, 300)
    const w = mountMenu({ items: RICH_ITEMS })
    mockMenuGeometry(() => rectOf(200, 250, 24, 24), { width: 160, height: 120 })
    await trigger(w).trigger('click')
    await flushPromises()
    const el = menu(w).element as HTMLElement
    // 下方 top=278 放不下 120 高；上方 top=250-4-120=126
    expect(el.style.top).toBe('126px')
  })

  it('上下都放不下时仍夹在视口内（8px 边距，不越出顶边）', async () => {
    setViewport(400, 120)
    const w = mountMenu({ items: RICH_ITEMS })
    mockMenuGeometry(() => rectOf(200, 50, 24, 24), { width: 160, height: 80 })
    await trigger(w).trigger('click')
    await flushPromises()
    expect((menu(w).element as HTMLElement).style.top).toBe('8px')
  })

  it('窗口 resize / 滚动时更新定位（不遗留越出视口的位置）', async () => {
    setViewport(400, 600)
    const w = mountMenu({ items: RICH_ITEMS })
    let triggerRect = rectOf(200, 100, 24, 24)
    mockMenuGeometry(() => triggerRect, { width: 160, height: 80 })
    await trigger(w).trigger('click')
    await flushPromises()
    const el = menu(w).element as HTMLElement
    expect(el.style.top).toBe('128px')

    triggerRect = rectOf(200, 500, 24, 24)
    window.dispatchEvent(new Event('resize'))
    await nextTick()
    expect(el.style.top).toBe('416px')

    triggerRect = rectOf(200, 250, 24, 24)
    window.dispatchEvent(new Event('scroll'))
    await nextTick()
    expect(el.style.top).toBe('278px')
  })
})

describe('MoreMenu #1380 焦点归还与触屏命中区', () => {
  it('点击外部 / Tab 收起不把焦点强行还给触发按钮；选择与 Esc 才归还', async () => {
    const w = mountMenu()
    await trigger(w).trigger('click')
    const first = itemByTest(w, 'change_password')
    ;(first.element as HTMLElement).focus()
    const outside = document.createElement('button')
    document.body.appendChild(outside)
    outside.focus()
    outside.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    await nextTick()
    expect(menu(w).exists()).toBe(false)
    expect(document.activeElement).toBe(outside)
    expect(document.activeElement).not.toBe(trigger(w).element)

    await trigger(w).trigger('click')
    const item = itemByTest(w, 'change_password')
    ;(item.element as HTMLElement).focus()
    const tabEvent = new KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true })
    item.element.dispatchEvent(tabEvent)
    await nextTick()
    expect(menu(w).exists()).toBe(false)
    expect(tabEvent.defaultPrevented).toBe(false)
    expect(document.activeElement).not.toBe(trigger(w).element)
  })

  it('触屏粗指针下触发器与菜单项有 44px 最小命中区（样式规则文本）', () => {
    const file = join(dirname(fileURLToPath(import.meta.url)), '..', 'MoreMenu.vue')
    const source = readFileSync(file, 'utf8')
    const media = source.match(/@media \(pointer: coarse\)\s*\{([\s\S]*?)\n\}/)
    expect(media, 'MoreMenu.vue 缺少 @media (pointer: coarse) 块').not.toBeNull()
    const block = media![1]
    expect(block).toMatch(/\.more-menu__trigger\s*\{[^}]*min-height:\s*44px/)
    expect(block).toMatch(/\.more-menu__trigger\s*\{[^}]*min-width:\s*44px/)
    expect(block).toMatch(/\.more-menu__item\s*\{[^}]*min-height:\s*44px/)
  })
})

describe('MoreMenu #1381 自定义菜单项 testId', () => {
  it('菜单项 testId 可自定义（data-test 用自定义值）；未提供时保持 more-menu-item-<key> 默认', async () => {
    const w = mountMenu({
      items: [
        { key: 'audit', label: '操作记录', icon: 'history', testId: 'strategy-file-action-audit' },
        { key: 'trash', label: '回收站 / 历史', icon: 'Delete', testId: 'strategy-file-action-trash' },
        { key: 'plain', label: '默认项' },
      ],
    })
    await trigger(w).trigger('click')
    expect(w.find('[data-test="strategy-file-action-audit"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-action-trash"]').exists()).toBe(true)
    expect(w.find('[data-test="more-menu-item-audit"]').exists()).toBe(false)
    expect(w.find('[data-test="more-menu-item-plain"]').exists()).toBe(true)
    expect(menu(w).findAll('[role="menuitem"]').map(i => i.attributes('data-test'))).toEqual([
      'strategy-file-action-audit',
      'strategy-file-action-trash',
      'more-menu-item-plain',
    ])
  })
})

import { describe, it, expect, afterEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { defineComponent, h, nextTick } from 'vue'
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

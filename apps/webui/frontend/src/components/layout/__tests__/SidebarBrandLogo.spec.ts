import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { useAuthStore } from '@/stores/auth'
import Sidebar from '../Sidebar.vue'

// 侧边栏品牌资产（#1372）：logo 改单色（几何不变），「关于」标题的悬空品牌 token 收口。
// 与 #207 A4 类似，单独成文件以保持每项「独立可回滚」。

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
  RouterLink: { template: '<a><slot /></a>' },
}))

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub"><slot /><slot name="footer" /></div>',
  },
  RouterLink: { template: '<a><slot /></a>' },
}

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const SIDEBAR_VUE = join(SPEC_DIR, '..', 'Sidebar.vue')
const LOGO_SVG = join(SPEC_DIR, '..', '..', '..', '..', 'public', 'icons', 'builtin', 'DZ-Bolt.svg')

// 旧资产的几何：圆角方块 + 块状 T（#1372 只换颜色、去渐变，path d 必须逐字不变）
const OLD_PATH_D =
  'M4.5,5.5 Q4.5,5 5,5 L19,5 Q19.5,5 19.5,5.5 L19.5,8 Q19.5,8.5 19,8.5 L14.75,8.5 L14.75,18.5 Q14.75,19 14.25,19 L9.75,19 Q9.25,19 9.25,18.5 L9.25,8.5 L5,8.5 Q4.5,8.5 4.5,8 Z'

async function mountSidebar() {
  const auth = useAuthStore()
  auth.user = {
    id: 1, username: 'admin', display_name: 'Admin', email: 'a@x.com',
    role: 'admin', status: 'online', created_at: '2026-08-01',
  }
  const wrapper = mount(Sidebar, {
    props: { collapsed: false, mobileOpen: false, isMobile: false },
    global: { stubs },
  })
  await flushPromises()
  return wrapper
}

describe('#1372 DZ-Bolt 单色 logo 资产', () => {
  const svg = readFileSync(LOGO_SVG, 'utf8')

  it('是单色：无渐变定义、无 url(#) 引用、无旧品牌紫', () => {
    expect(svg).not.toContain('linearGradient')
    expect(svg).not.toContain('<stop')
    expect(svg).not.toContain('url(#')
    expect(svg).not.toMatch(/#(?:5B4FEE|4238D0|4B3FE3)\b/i)
  })

  it('几何逐字不变：viewBox / rect 圆角方块 / path d 与旧几何一致，仅换 fill', () => {
    expect(svg).toContain('viewBox="0 0 24 24"')
    const rects = svg.match(/<rect\b[^>]*>/g) ?? []
    const paths = svg.match(/<path\b[^>]*>/g) ?? []
    expect(rects, '应恰好 1 个 rect').toHaveLength(1)
    expect(paths, '应恰好 1 个 path').toHaveLength(1)
    for (const attr of ['width="24"', 'height="24"', 'rx="6"']) {
      expect(rects[0], `rect 几何属性 ${attr} 变了`).toContain(attr)
    }
    expect(rects[0], 'rect 底色应为浅纸色').toContain('fill="#F9FAFB"')
    expect(paths[0], 'path d 几何逐字不变').toContain(`d="${OLD_PATH_D}"`)
    expect(paths[0], 'T 字应为中性墨色').toContain('fill="#0F1115"')
  })
})

describe('#1372 侧边栏品牌入口', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('渲染单色 logo：src 指向 DZ-Bolt.svg，alt 为空（装饰性图片）', async () => {
    const wrapper = await mountSidebar()
    const logo = wrapper.find('img.sidebar-brand-logo')
    expect(logo.exists(), '缺少 .sidebar-brand-logo').toBe(true)
    expect(logo.attributes('src')).toBe('/icons/builtin/DZ-Bolt.svg')
    expect(logo.attributes('alt')).toBe('')
  })

  it('「关于」标题消费 --text-brand，不再引用悬空 token --brand-primary', () => {
    const sfc = readFileSync(SIDEBAR_VUE, 'utf8')
    const rule = /\.sidebar-about-title\s*\{[^}]*\}/.exec(sfc)
    expect(rule, 'Sidebar.vue 缺少 .sidebar-about-title 规则').not.toBeNull()
    expect(rule![0]).toContain('color: var(--text-brand)')
    expect(rule![0]).not.toContain('--brand-primary')
  })
})

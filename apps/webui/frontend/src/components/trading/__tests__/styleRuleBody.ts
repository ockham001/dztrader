/**
 * 交易数据四个 tab + 数据管理页（DataView）的**样式规则文本断言**共用 helper。
 *
 * #801 把四个 tab 的逐字副本收敛到这里；#808 把 `views/__tests__/DataView.spec.ts` 的同类
 * 实现也纳入 —— 同一断言实现只留一份。
 *
 * scoped style 在 jsdom 里不注入，横向滚动 / grid 宽度只能从组件 SFC 源码里取规则体
 * 做文本断言；各 spec 各抄一份就是同一事实多处定义（与 `exportTestHelpers.ts` 同一理由）。
 */
import { expect } from 'vitest'

/**
 * 生成「取某组件 SFC 源码里某选择器的规则体」的函数。
 *
 * 选择器按整行字面量匹配；匹配不到时由 `expect` 报错，失败信息带组件名与选择器。
 *
 * @param source 组件 SFC 源码（调用方 `readFileSync` 读入）
 * @param component 组件文件名（如 `OrdersTab.vue` / `DataView.vue`），仅用于失败信息
 */
export function createStyleRuleBody(
  source: string,
  component: string,
): (selector: string) => string {
  return (selector: string): string => {
    const escaped = selector.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
    const match = source.match(new RegExp(`(?:^|\\n)${escaped}\\s*\\{([^}]*)\\}`))
    expect(match, `${component} 缺少样式规则 ${selector}`).not.toBeNull()
    return match![1]
  }
}

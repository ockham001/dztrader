/**
 * 测试用**视口桩**（`matchMedia` 的最小可编程实现，#854 / #858）。
 *
 * jsdom 没有 `matchMedia`，而 `composables/useBreakpoint` 在 setup 期就调 `window.matchMedia`——
 * 任何挂载「含窄屏行为分支」组件的 spec 不装桩都会直接抛错（`matchMedia is not a function`）。
 * 装一个可编程的桩才能让窄屏档**真的生效**，而不是像 2013 那代实现那样用 `@media` 规则文本做
 * 间接断言（CSS 是否生效无法验证）。
 *
 * 放在 `src/test-utils/` 而不是某个组件的 `__tests__/` 下：消费方既包括各列表 tab 的 spec，也包括
 * 整页壳（`views/__tests__/TradingDataView.spec.ts`，它 `v-show` 挂载全部 tab）。多份逐字副本就是
 * 同一事实多处定义（与 `clipboard.ts` / `exportTestHelpers.ts` / `styleRuleBody.ts` 同一理由）。
 */
import { vi } from 'vitest'

/**
 * 把当前视口宽度装成一个 `matchMedia` 桩（只应答 `min-width: Npx` 查询，与
 * `useBreakpoint` 的查询形态一一对应）。
 *
 * 每次调用都重新 `stubGlobal`，因此同一用例内可以先宽屏挂载、再 `installViewport(500)`
 * 后重新挂载来断言窄屏行为；恢复由 `vi.unstubAllGlobals()` 负责（放 afterEach）。
 */
export function installViewport(width: number): void {
  vi.stubGlobal('matchMedia', (query: string) => {
    const minWidth = /min-width:\s*(\d+)px/.exec(query)
    return {
      matches: minWidth ? width >= Number(minWidth[1]) : false,
      media: query,
      onchange: null,
      addListener: () => {},
      removeListener: () => {},
      addEventListener: () => {},
      removeEventListener: () => {},
      dispatchEvent: () => false,
    }
  })
}

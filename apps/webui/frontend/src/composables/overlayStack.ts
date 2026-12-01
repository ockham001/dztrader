/**
 * 浮层**关闭顺序**的唯一真相源（#552）。
 *
 * ## 为什么需要它
 *
 * 「按一次 Esc 只关最上面那一层」这条语义，在 #552 之前只由焦点陷阱栈隐式表达
 * （`useFocusTrap` 的 `activeTraps`）。非模态浮窗（#552）的**定义**就是不抢焦点、不锁滚动、
 * 不进陷阱——因此它无法join那个栈，但它仍然必须参与「Esc 关谁」的排序：
 * 同时有业务模态对话框与浮窗时，按一次 Esc 只能关掉最上面那一层，否则一次按键关两层，
 * 键盘用户无法预期关掉了什么。
 *
 * 所以把两件事拆开：
 *   - **会话顺序 / 关闭顺序**（本文件）——所有可被 Esc 关闭的浮层都注册，Esc 用它判作用域；
 *   - **焦点语义**（`useFocusTrap`）——只有模态用：Tab 循环、打开时移入焦点、关闭时还原。
 *
 * 浮窗只进前者、不进后者。这正是票面「不使用既有模态对话框组件，也不复用它的焦点陷阱」
 * 的落地形态：共享的是**顺序**，不是**焦点**。
 *
 * ## 为什么顺序不按 z-index 排
 *
 * 视觉层级是「谁盖住谁」，会话顺序是「谁后打开」。两者在绝大多数浮层上恰好一致，因此
 * 用 z-index 排序看起来可行——但本票只有一个**常驻**浮窗实例：它跨页面停留数分钟，
 * 期间可能被业务模态打开过。若按 z-index 排，浮窗（600）永远低于模态（1000）而排在前，
 * 于是用户在浮窗里填了一半、弹出改密框、关掉改密框之后，下一次 Esc 关的是**用户正看着的
 * 浮窗**而不是刚刚关掉那一层的上一层——把「层级」当成了「会话顺序」。所以顺序只按
 * **注册先后**，即打开先后。
 *
 * ## 与 CSS 层级的对应
 *
 * 视觉次序的**唯一登记处**是 `assets/css/layout.css` 头部那段叠层注释（它列全每一档，
 * 并指向实现位置）；`DESIGN.md`「Non-modal floating window」段给规则与理由。两处必须共同满足
 * 「浮窗高于侧栏/顶栏/下拉，低于模态遮罩与 toast」。关闭次序即本文件。两者不必逐值相同。
 */

const stack: symbol[] = []

/** 栈顶（最后注册且仍存活）的浮层令牌；空栈返回 null */
function topToken(): symbol | null {
  return stack.length > 0 ? stack[stack.length - 1] : null
}

/** 一层浮层的注册句柄 */
export interface OverlayHandle {
  /** 本层是否为当前最上层（Esc 等「一次只该关一层」的快捷键用它做作用域判断） */
  isTopmost: () => boolean
  /** 出栈；重复调用安全（no-op） */
  unregister: () => void
}

/**
 * 注册一层浮层，返回判定 `isTopmost` 与出栈用的句柄。
 *
 * **调用方义务**：打开时注册、关闭**与卸载**时都必须 `unregister`。漏掉卸载会让死令牌一直
 * 压在栈顶，下层的 Esc 永久失效（`isTopmost()` 恒为 false，形成「按 Esc 什么都不发生」的
 * 死窗口）。`useFocusTrap` 与本票的浮窗都已各自在卸载钩子里兜住这一点。
 */
export function registerOverlay(): OverlayHandle {
  const token = Symbol('overlay')

  function unregister(): void {
    const idx = stack.indexOf(token)
    if (idx !== -1) stack.splice(idx, 1)
  }

  stack.push(token)

  return {
    isTopmost: () => topToken() === token,
    unregister,
  }
}

/**
 * 当前栈深度。仅供测试断言「用例结束后没有泄漏的注册」。
 *
 * 它是模块级单例：某条用例中途失败会留下脏状态，让后续用例级联误判成「注册表坏了」。
 * 用它把泄漏变成一条明确的失败，而不是一串看不懂的连环红。
 */
export function overlayStackDepth(): number {
  return stack.length
}

/** 强制清空注册表。**仅供测试 `afterEach` 使用**（理由同 `overlayStackDepth`）。 */
export function resetOverlayStackForTest(): void {
  stack.length = 0
}

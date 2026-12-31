import { describe, it, expect } from 'vitest'
import {
  MIN_VISIBLE_EDGE,
  RESIZABLE_MIN_SIZE,
  SNAP_DISTANCE,
  clampToViewport,
  clampWindowSize,
  containWindow,
  defaultPosition,
  dragOffset,
  formForTier,
  maximizedKeyFor,
  maximizedRect,
  parseStoredMaximized,
  parseStoredPosition,
  parseStoredSize,
  positionKeyFor,
  serializePosition,
  serializeStoredMaximized,
  serializeStoredSize,
  SHEET_CLOSE_OVERSHOOT,
  sheetDropAction,
  sheetHeightFor,
  sheetSnapFor,
  shouldCloseSheet,
  sizeKeyFor,
  snapToEdges,
  type Rect,
} from '../floatingWindow'

// 非模态浮窗的纯逻辑层（#552）。全部断言「输入 → 输出」，不挂组件、不碰 DOM：
// 票面要求「拖动与夹紧为纯函数或可测逻辑」，这些缺陷在真机上只在特定窗口尺寸下复现
// （缩小窗口后浮窗跑到视口外 → 用户找不到它），纯函数是唯一能逐条钉住它们的接缝。

const VIEWPORT = { width: 1280, height: 800 }
const SIZE = { width: 420, height: 520 }

function rect(x: number, y: number, size = SIZE): Rect {
  return { x, y, ...size }
}

describe('clampToViewport × 拖到视口外（#552 AC）', () => {
  it('完全在视口内时原样返回', () => {
    expect(clampToViewport(rect(100, 100), VIEWPORT)).toMatchObject({ x: 100, y: 100 })
  })

  it('拖到右侧之外 → 夹回，且仍留有可抓取的最小可见宽度', () => {
    const out = clampToViewport(rect(5000, 100), VIEWPORT)
    // 不能整块出去：至少 MIN_VISIBLE_EDGE 宽留在视口内
    expect(out.x).toBe(VIEWPORT.width - MIN_VISIBLE_EDGE)
    expect(out.x).toBeLessThan(VIEWPORT.width)
  })

  it('拖到左侧之外 → 夹回，右侧仍露出可抓取宽度', () => {
    const out = clampToViewport(rect(-5000, 100), VIEWPORT)
    expect(out.x).toBe(-SIZE.width + MIN_VISIBLE_EDGE)
    // 浮窗右边缘必须仍在视口内（否则关闭按钮与标题栏都点不到）
    expect(out.x + SIZE.width).toBeGreaterThan(0)
  })

  it('拖到视口上方之外 → y 不小于 0（标题栏是唯一把手与关闭按钮所在）', () => {
    const out = clampToViewport(rect(100, -5000), VIEWPORT)
    expect(out.y).toBe(0)
  })

  it('拖到视口下方之外 → 至少留出最小可见高度', () => {
    const out = clampToViewport(rect(100, 5000), VIEWPORT)
    expect(out.y).toBe(VIEWPORT.height - MIN_VISIBLE_EDGE)
  })

  it('浮窗比视口还高时，标题栏不会被推出视口上沿', () => {
    // 窗口高 2000 > 视口 800：此时 maxY < minY 的常规夹紧会失效，必须由 minY=0 兜住。
    // 期望 y=0（贴顶）：标题栏必须在视口内，剩余内容向下溢出是可以接受的。
    const tall = rect(10, -5000, { width: 420, height: 2000 })
    const out = clampToViewport(tall, { width: 1280, height: 800 })
    expect(out.y).toBe(0)
  })

  it('浮窗比视口还宽时，至少留出可抓取宽度（不会整块消失）', () => {
    const wide = rect(-5000, 10, { width: 2000, height: 520 })
    const out = clampToViewport(wide, { width: 1280, height: 800 })
    expect(out.x).toBe(-2000 + MIN_VISIBLE_EDGE)
    // 右边缘必须落在视口内（关闭按钮在标题栏右端，否则点不到）
    expect(out.x + 2000).toBeGreaterThan(0)
  })

  it('尺寸原样透传（夹紧只动位置）', () => {
    const out = clampToViewport(rect(-999, -999), VIEWPORT)
    expect({ width: out.width, height: out.height }).toEqual(SIZE)
  })

  it('NaN 坐标不会产出 NaN（脏输入回落到左/上边界）', () => {
    const out = clampToViewport(rect(Number.NaN, Number.NaN), VIEWPORT)
    expect(Number.isFinite(out.x)).toBe(true)
    expect(Number.isFinite(out.y)).toBe(true)
  })
})

describe('snapToEdges × 平板贴边吸附（#552 AC「平板宽度下贴边吸附」）', () => {
  const TABLET = { width: 800, height: 1024 }

  it('靠近左边缘 → 吸到左侧（留 margin）', () => {
    const out = snapToEdges(rect(4, 200), TABLET)
    expect(out.x).toBe(8)
  })

  it('靠近右边缘 → 吸到右侧（留 margin）', () => {
    const nearRight = rect(TABLET.width - 420 - 4, 200)
    const out = snapToEdges(nearRight, TABLET)
    expect(out.x).toBe(TABLET.width - 420 - 8)
  })

  it('远离两侧 → 不吸附，位置保持（只夹紧）', () => {
    const center = rect(200, 200)
    const out = snapToEdges(center, TABLET)
    expect(out.x).toBe(200)
  })

  it('吸附距离边界：恰好等于 SNAP_DISTANCE 仍吸附，超过则不吸附', () => {
    expect(snapToEdges(rect(SNAP_DISTANCE, 100), TABLET).x).toBe(8)
    expect(snapToEdges(rect(SNAP_DISTANCE + 1, 100), TABLET).x).toBe(SNAP_DISTANCE + 1)
  })

  it('吸附结果不会越过右边界（浮窗比视口宽时夹到 0）', () => {
    const out = snapToEdges(rect(10, 10, { width: 5000, height: 300 }), TABLET)
    expect(out.x).toBeLessThanOrEqual(0)
  })

  it('吸附也夹紧纵向（不能因为吸附绕过夹紧）', () => {
    const out = snapToEdges(rect(4, -900), TABLET)
    expect(out.y).toBe(0)
  })
})

describe('formForTier × 三端形态（#552 AC）', () => {
  it('桌面档（lg/xl）→ 自由拖动浮窗', () => {
    expect(formForTier('lg')).toBe('floating')
    expect(formForTier('xl')).toBe('floating')
  })

  it('平板档（md，768–1023）→ 贴边吸附', () => {
    expect(formForTier('md')).toBe('edge-snapped')
  })

  it('窄屏（base/sm，<768）→ 底部面板', () => {
    expect(formForTier('base')).toBe('bottom-sheet')
    expect(formForTier('sm')).toBe('bottom-sheet')
  })

  it('md 以下全部是面板、md 及以上全部是浮窗（无未覆盖档位）', () => {
    const tiers = ['base', 'sm', 'md', 'lg', 'xl'] as const
    const sheet = tiers.filter(t => formForTier(t) === 'bottom-sheet')
    expect(sheet).toEqual(['base', 'sm'])
  })
})

describe('位置记忆（#552 AC「关闭再打开，位置恢复」）', () => {
  it('按窗口尺寸档位分键：五个档位互不覆盖（票面「按窗口尺寸档位存」）', () => {
    const tiers = ['base', 'sm', 'md', 'lg', 'xl'] as const
    const keys = new Set(tiers.map(t => positionKeyFor(t, 'dz')))
    expect(keys.size).toBe(tiers.length)
  })

  it('lg 与 xl 分开记（不是三态形态折叠）', () => {
    // 票面要求按「档位」而不是按「形态」：两个档位的合法坐标范围不同，
    // 共用一条记录会让换档回来时的位置依赖夹紧结果而非用户上次的选择。
    expect(positionKeyFor('lg', 'dz')).not.toBe(positionKeyFor('xl', 'dz'))
  })

  it('序列化 → 解析往返保真（取整像素）', () => {
    const raw = serializePosition({ x: 12.4, y: 99.6 })
    expect(parseStoredPosition(raw)).toEqual({ x: 12, y: 100 })
  })

  it('空值 / 脏值 / 手改的 localStorage 内容都返回 null，不抛异常', () => {
    // 抛错会让浮窗**打不开**（DevTools 手改 localStorage 是很常见的调试动作）
    expect(parseStoredPosition(null)).toBeNull()
    expect(parseStoredPosition('')).toBeNull()
    expect(parseStoredPosition('not json')).toBeNull()
    expect(parseStoredPosition('null')).toBeNull()
    expect(parseStoredPosition('[1,2]')).toBeNull()
    expect(parseStoredPosition('{"x":"10","y":20}')).toBeNull()
    expect(parseStoredPosition('{"y":20}')).toBeNull()
  })

  it('非有限数（Infinity / NaN 经 JSON 变成 null）不算有效位置', () => {
    expect(parseStoredPosition('{"x":null,"y":20}')).toBeNull()
    expect(parseStoredPosition('{"x":1e999,"y":20}')).toBeNull()
  })
})

describe('defaultPosition（首次打开的位置，用户 2026-12-01 选定居中偏上）', () => {
  it('水平居中', () => {
    const p = defaultPosition(SIZE, VIEWPORT)
    // 左右留白相等（允许 1px 取整误差）
    const left = p.x
    const right = VIEWPORT.width - (p.x + SIZE.width)
    expect(Math.abs(left - right)).toBeLessThanOrEqual(1)
  })

  it('靠上但不是贴顶（y 是视口高度的一小段）', () => {
    const p = defaultPosition(SIZE, VIEWPORT)
    expect(p.y).toBeGreaterThan(0)
    expect(p.y).toBeLessThan(VIEWPORT.height / 2)
    // 落在上 1/4 区域内：够显眼但不挡主体内容中段
    expect(p.y).toBeLessThan(VIEWPORT.height / 4)
  })

  it('不越出视口右/下边界', () => {
    const p = defaultPosition(SIZE, VIEWPORT)
    expect(p.x + SIZE.width).toBeLessThanOrEqual(VIEWPORT.width)
    expect(p.y + SIZE.height).toBeLessThanOrEqual(VIEWPORT.height)
  })

  it('小视口下不会给出负 x，也不会贴到 0', () => {
    const p = defaultPosition(SIZE, { width: 300, height: 400 })
    expect(p.x).toBeGreaterThanOrEqual(0)
    // y 的下限是 FLOATING_MARGIN，不能是 0（会被顶栏/浏览器 chrome 吃掉）
    expect(p.y).toBeGreaterThan(0)
  })
})

describe('dragOffset', () => {
  it('保持「抓住的那一点」不动', () => {
    // 浮窗在 (100,200)，指针按在 (120,230) → 偏移 (20,30)
    expect(dragOffset({ x: 120, y: 230 }, { x: 100, y: 200 })).toEqual({ x: 20, y: 30 })
  })
})

describe('底部面板停靠（#552 AC「可上拉全屏、下滑关闭」）', () => {
  it('高度按进度线性插值', () => {
    expect(sheetHeightFor(0, 400, 800)).toBe(400)
    expect(sheetHeightFor(1, 400, 800)).toBe(800)
    expect(sheetHeightFor(0.5, 400, 800)).toBe(600)
  })

  it('进度超出 0..1 被夹紧（拖动过量不会算出荒谬高度）', () => {
    expect(sheetHeightFor(-3, 400, 800)).toBe(400)
    expect(sheetHeightFor(9, 400, 800)).toBe(800)
  })

  it('过中点吸附到展开，否则收起', () => {
    expect(sheetSnapFor(0.5)).toBe('expanded')
    expect(sheetSnapFor(0.51)).toBe('expanded')
    expect(sheetSnapFor(0.49)).toBe('collapsed')
    expect(sheetSnapFor(0)).toBe('collapsed')
  })
})

describe('底部面板下滑关闭（#552 AC「下滑关闭」）', () => {
  it('收起态之下继续下滑超过阈值 → 关闭', () => {
    // 进度变负 = 已在收起态之下继续下滑
    expect(shouldCloseSheet(-SHEET_CLOSE_OVERSHOOT)).toBe(true)
    expect(shouldCloseSheet(-0.6)).toBe(true)
  })

  it('收起态附近（未超阈值）→ 不关闭，只是收起', () => {
    expect(shouldCloseSheet(0)).toBe(false)
    expect(shouldCloseSheet(-0.1)).toBe(false)
    // 差一点点不够
    expect(shouldCloseSheet(-SHEET_CLOSE_OVERSHOOT + 0.01)).toBe(false)
  })

  it('从展开态往下拖（进度降到 0 以上）= 收起，不是关闭', () => {
    // 这条是本文件「收起 ≠ 关闭」的核心：用户想收回去继续看背后的表，不能被误关
    expect(shouldCloseSheet(0.9)).toBe(false)
    expect(shouldCloseSheet(0.4)).toBe(false)
    expect(shouldCloseSheet(0.01)).toBe(false)
  })

  it('sheetDropAction 三态：展开 / 收起 / 关闭', () => {
    expect(sheetDropAction(0.9)).toBe('expanded')
    expect(sheetDropAction(0.3)).toBe('collapsed')
    expect(sheetDropAction(-0.5)).toBe('close')
  })

  it('阈值是显式常量而非魔数（改动它会连带改行为，测试钉住量级）', () => {
    expect(SHEET_CLOSE_OVERSHOOT).toBeGreaterThan(0)
    expect(SHEET_CLOSE_OVERSHOOT).toBeLessThan(0.5)
  })
})

// 可调尺寸的纯几何与记忆键（#1174，契约 rest §4 / DESIGN.md「Resizable」）：
// 默认 560×600、高度夹 min(600, 视口高−48)；最小 360×320；最大视口−48；
// 尺寸记忆按窗口 scope + 视口档位分键，与位置记忆互不覆盖。
describe('clampWindowSize × 可调尺寸边界（#1174）', () => {
  const CONSOLE_DEFAULT = { width: 560, height: 600 }

  it('默认 560×600 在常见视口内原样生效（高度真正生效）', () => {
    expect(clampWindowSize(CONSOLE_DEFAULT, { width: 1280, height: 800 })).toEqual(CONSOLE_DEFAULT)
    expect(clampWindowSize(CONSOLE_DEFAULT, { width: 1280, height: 900 })).toEqual(CONSOLE_DEFAULT)
  })

  it('默认高度由 min(600, 视口高−48) 夹紧', () => {
    expect(clampWindowSize(CONSOLE_DEFAULT, { width: 1280, height: 600 }).height).toBe(552)
    expect(clampWindowSize(CONSOLE_DEFAULT, { width: 1280, height: 500 }).height).toBe(452)
    // 视口足够高时仍是 600（不能被 max 抬高成别的值）
    expect(clampWindowSize(CONSOLE_DEFAULT, { width: 1280, height: 1200 }).height).toBe(600)
  })

  it('最小 360×320：小于下限的尺寸被抬到下限', () => {
    expect(RESIZABLE_MIN_SIZE).toEqual({ width: 360, height: 320 })
    expect(clampWindowSize({ width: 100, height: 100 }, VIEWPORT)).toEqual({ width: 360, height: 320 })
    expect(clampWindowSize({ width: 0, height: 0 }, VIEWPORT)).toEqual(RESIZABLE_MIN_SIZE)
    expect(clampWindowSize({ width: -500, height: Number.NaN }, VIEWPORT)).toEqual(RESIZABLE_MIN_SIZE)
  })

  it('最大为视口 − 48（宽高各自夹紧）', () => {
    expect(clampWindowSize({ width: 5000, height: 5000 }, VIEWPORT)).toEqual({
      width: 1280 - 48,
      height: 800 - 48,
    })
    expect(clampWindowSize({ width: 5000, height: 400 }, { width: 900, height: 700 })).toEqual({
      width: 900 - 48,
      height: 400,
    })
  })

  it('视口比最小尺寸还小时以不越界优先（上限压过下限）', () => {
    // 桌面/平板视口宽 ≥768 不会触发宽度分支；高度可能极矮。窗口不越界是硬要求。
    expect(clampWindowSize({ width: 500, height: 500 }, { width: 1280, height: 300 })).toEqual({
      width: 500,
      height: 300 - 48,
    })
  })

  it('取整像素（拖动/缩放产生的浮点像素不落进存储）', () => {
    expect(clampWindowSize({ width: 560.4, height: 600.6 }, VIEWPORT)).toEqual({
      width: 560,
      height: 601,
    })
  })
})

describe('尺寸记忆键与存储解析（#1174，沿用位置记忆的 scope + 档位规则）', () => {
  it('按窗口 scope + 视口档位分键，且不与位置记忆键冲突', () => {
    expect(sizeKeyFor('xl', 'dzstrategyconsole')).toBe('dzstrategyconsole:size:xl')
    const tiers = ['base', 'sm', 'md', 'lg', 'xl'] as const
    const keys = new Set(tiers.map(t => sizeKeyFor(t, 'dz')))
    expect(keys.size).toBe(tiers.length)
    for (const tier of tiers) {
      expect(sizeKeyFor(tier, 'dz')).not.toBe(positionKeyFor(tier, 'dz'))
    }
    expect(sizeKeyFor('xl', 'dzstrategyconsole')).not.toBe(sizeKeyFor('xl', 'dzfloating'))
  })

  it('序列化 → 解析往返保真（取整像素）', () => {
    const raw = serializeStoredSize({ width: 560.4, height: 600.6 })
    expect(parseStoredSize(raw)).toEqual({ width: 560, height: 601 })
  })

  it('空值 / 脏值 / 手改的 localStorage 内容都返回 null，不抛异常', () => {
    expect(parseStoredSize(null)).toBeNull()
    expect(parseStoredSize('')).toBeNull()
    expect(parseStoredSize('not json')).toBeNull()
    expect(parseStoredSize('null')).toBeNull()
    expect(parseStoredSize('[560,600]')).toBeNull()
    expect(parseStoredSize('{"width":"560","height":600}')).toBeNull()
    expect(parseStoredSize('{"width":560}')).toBeNull()
    expect(parseStoredSize('{"width":null,"height":600}')).toBeNull()
    expect(parseStoredSize('{"width":1e999,"height":600}')).toBeNull()
  })
})

describe('containWindow × 可调窗口整窗不越界（#1174 AC「窗口不越界」）', () => {
  it('完整在视口内时位置原样保留，尺寸透传', () => {
    const input = rect(100, 80)
    expect(containWindow(input, VIEWPORT)).toEqual(input)
  })

  it('右 / 下越界 → 左 / 上移，使右 / 下边贴住视口边', () => {
    // 560×600 窗口在 1280×800 内合法左/上范围是 [0, 720] × [0, 200]
    const out = containWindow(rect(1232, 752, { width: 560, height: 600 }), VIEWPORT)
    expect(out).toEqual({ x: 1280 - 560, y: 800 - 600, width: 560, height: 600 })
    expect(out.x + out.width).toBeLessThanOrEqual(VIEWPORT.width)
    expect(out.y + out.height).toBeLessThanOrEqual(VIEWPORT.height)
  })

  it('左上越界 → 夹回 0（标题栏不会被推出上沿）', () => {
    expect(containWindow(rect(-500, -300), VIEWPORT)).toMatchObject({ x: 0, y: 0 })
  })

  it('窗口比视口还大时贴左上，不产出负坐标或反向范围', () => {
    const wide = containWindow(rect(100, 100, { width: 500, height: 400 }), { width: 300, height: 200 })
    expect(wide).toMatchObject({ x: 0, y: 0 })
  })

  it('NaN 坐标回落 0', () => {
    const out = containWindow(rect(Number.NaN, Number.NaN), VIEWPORT)
    expect(out).toMatchObject({ x: 0, y: 0 })
  })
})

// 最大化 / 还原与自定义最小尺寸（#1313，契约 rest §4「策略文件工作区」/ DESIGN.md
// 「Maximize / restore」「Resizable」）：最大化几何铺满视口；最大化状态与位置 / 尺寸记忆
// 同用 scope + 档位规则但键位独立（`:maximized:` 段）；可调尺寸下限可由调用方覆盖。
describe('clampWindowSize × 调用方自定义 minSize（#1313）', () => {
  const WORKSPACE_MIN = { width: 480, height: 360 }
  const WORKSPACE_DEFAULT = { width: 880, height: 640 }

  it('不传第三参时沿用 RESIZABLE_MIN_SIZE（旧调用与既有断言不变）', () => {
    expect(clampWindowSize({ width: 100, height: 100 }, VIEWPORT))
      .toEqual(clampWindowSize({ width: 100, height: 100 }, VIEWPORT, RESIZABLE_MIN_SIZE))
  })

  it('自定义 480×360：小于下限的尺寸被抬到 480×360', () => {
    expect(clampWindowSize({ width: 100, height: 100 }, VIEWPORT, WORKSPACE_MIN))
      .toEqual({ width: 480, height: 360 })
    expect(clampWindowSize({ width: 479, height: 359 }, VIEWPORT, WORKSPACE_MIN))
      .toEqual({ width: 480, height: 360 })
    expect(clampWindowSize({ width: 500, height: 400 }, VIEWPORT, WORKSPACE_MIN))
      .toEqual({ width: 500, height: 400 })
  })

  it('自定义 minSize 仍受视口 − 48 上限约束（宽高各自夹紧）', () => {
    expect(clampWindowSize({ width: 5000, height: 5000 }, { width: 1280, height: 900 }, WORKSPACE_MIN))
      .toEqual({ width: 1280 - 48, height: 900 - 48 })
    expect(clampWindowSize(WORKSPACE_DEFAULT, VIEWPORT, WORKSPACE_MIN)).toEqual(WORKSPACE_DEFAULT)
    expect(clampWindowSize(WORKSPACE_DEFAULT, { width: 1280, height: 600 }, WORKSPACE_MIN))
      .toEqual({ width: 880, height: 600 - 48 })
  })

  it('视口小于自定义最小尺寸时以不越界优先（下限被压到上限）', () => {
    expect(clampWindowSize({ width: 500, height: 500 }, { width: 1280, height: 300 }, WORKSPACE_MIN))
      .toEqual({ width: 500, height: 300 - 48 })
    // 视口宽 400 → 上限 352 < 最小 480
    expect(clampWindowSize({ width: 500, height: 500 }, { width: 400, height: 800 }, WORKSPACE_MIN))
      .toEqual({ width: 400 - 48, height: 500 })
  })

  it('NaN 回落到自定义下限，浮点取整', () => {
    expect(clampWindowSize({ width: Number.NaN, height: Number.NaN }, VIEWPORT, WORKSPACE_MIN))
      .toEqual({ width: 480, height: 360 })
    expect(clampWindowSize({ width: 480.4, height: 360.6 }, VIEWPORT, WORKSPACE_MIN))
      .toEqual({ width: 480, height: 361 })
  })
})

describe('maximizedRect × 最大化几何（#1313）', () => {
  it('铺满视口：左上角贴原点、宽高等于视口', () => {
    expect(maximizedRect({ width: 1280, height: 800 }))
      .toEqual({ x: 0, y: 0, width: 1280, height: 800 })
    expect(maximizedRect({ width: 900, height: 900 }))
      .toEqual({ x: 0, y: 0, width: 900, height: 900 })
  })
})

describe('最大化记忆键与存储解析（#1313）', () => {
  it('按 scope + 档位分键，且与位置 / 尺寸记忆键互不覆盖', () => {
    expect(maximizedKeyFor('xl', 'dzstrategyfiles')).toBe('dzstrategyfiles:maximized:xl')
    expect(maximizedKeyFor('lg', 'dzstrategyfiles:admin')).toBe('dzstrategyfiles:admin:maximized:lg')
    const tiers = ['base', 'sm', 'md', 'lg', 'xl'] as const
    const keys = new Set(tiers.map(t => maximizedKeyFor(t, 'dz')))
    expect(keys.size).toBe(tiers.length)
    for (const tier of tiers) {
      expect(maximizedKeyFor(tier, 'dz')).not.toBe(positionKeyFor(tier, 'dz'))
      expect(maximizedKeyFor(tier, 'dz')).not.toBe(sizeKeyFor(tier, 'dz'))
    }
    expect(maximizedKeyFor('xl', 'dzstrategyfiles')).not.toBe(maximizedKeyFor('xl', 'dzfloating'))
  })

  it('序列化 / 解析成对：只有 "1" 是 true', () => {
    expect(serializeStoredMaximized(true)).toBe('1')
    expect(serializeStoredMaximized(false)).toBe('0')
    expect(parseStoredMaximized(serializeStoredMaximized(true))).toBe(true)
    expect(parseStoredMaximized(serializeStoredMaximized(false))).toBe(false)
    expect(parseStoredMaximized('1')).toBe(true)
    expect(parseStoredMaximized('0')).toBe(false)
  })

  it('空值 / 脏值一律 false，不抛异常', () => {
    expect(parseStoredMaximized(null)).toBe(false)
    expect(parseStoredMaximized('')).toBe(false)
    expect(parseStoredMaximized('true')).toBe(false)
    expect(parseStoredMaximized('false')).toBe(false)
    expect(parseStoredMaximized(' 1 ')).toBe(false)
    expect(parseStoredMaximized('yes')).toBe(false)
    expect(parseStoredMaximized('{"maximized":true}')).toBe(false)
    expect(parseStoredMaximized('not json')).toBe(false)
  })
})

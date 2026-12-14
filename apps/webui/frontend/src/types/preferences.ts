// 用户偏好（契约 rest §2.13）：按**用户**存储的小型结构化偏好，键由服务端登记。
//
// 与系统设置（契约 rest §2.7）的区别：系统设置是进程级 / 管理员级配置，改一次影响所有
// 用户；本文件描述的是每个用户各一份、只影响本人界面的偏好。
//
// 本文件只声明 wire 形态（与契约逐字段一致）。列状态对象（TableColumnState）是本地 +
// 远端两份来源组合后的形状，留在 composables/useTableColumnState，不与 wire 类型混用。

/**
 * 用户偏好读取 / 写入的**回读投影**（契约 rest §2.13）。
 *
 * - `value`：该偏好键的完整值；从未写入过时是 `null`（不是空对象）——客户端据此区分
 *   「空配置」与「服务端有配置」；
 * - `version`：该偏好的**结构版本号**，由服务端按已登记键维护（客户端不得指定）。
 *   与本地结构版本不符时由消费方按「无状态」回落，不在这里做猜测式迁移；
 * - `updated_at`：最后一次成功写入的 UTC ISO 8601 时间；无记录时 `null`。
 */
export interface UserPreferenceView {
  ok: boolean
  key: string
  value: Record<string, unknown> | null
  version: number
  updated_at: string | null
}

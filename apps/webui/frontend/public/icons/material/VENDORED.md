# Material Icon Theme 文件类型图标子集（vendored）

本目录的 SVG 是 [Material Icon Theme](https://github.com/material-extensions/vscode-material-icon-theme)
（VS Code 扩展 `material-icon-theme`）的**常用文件类型子集**，原样入库、不局部改写；由
`apps/webui/frontend/src/components/strategy/strategyFileIcons.ts` 的单一扩展名映射引用，
文件树 / 编辑器标签页 / 预览共用。目录图标（`explorer-folder-*`）与其余单色 UI 图标仍取
`public/icons/builtin/`（单色蒙版），不在本子集内。

| 项 | 值 |
|---|---|
| 组件 | Material Icon Theme（VS Code 扩展 `material-icon-theme`） |
| 版本 | **5.42.0** |
| 上游 | https://github.com/material-extensions/vscode-material-icon-theme |
| 发布物 | https://registry.npmjs.org/material-icon-theme/-/material-icon-theme-5.42.0.tgz |
| 发布物 SHA-256 | `ea6283e3fd2b30486a2584a664eb3e2af2ece00fbb278af2973a2793dd879c3d` |
| 许可 | MIT（Copyright (c) 2025 Material Extensions；全文见同目录 `LICENSE`） |
| 取用日期 | 2027-01-02 |
| 取用范围 | 上游包 `icons/` 下的 15 个文件类型图标（未改一字）与 `LICENSE` |

## 入库文件

| 文件 | 用途（扩展名 / 名称 → 图标 id） |
|---|---|
| `python.svg` | `py`、`pyw` → `python` |
| `c.svg` | `c` → `c` |
| `cpp.svg` | `cpp`、`cc`、`cxx`、`c++` → `cpp` |
| `h.svg` | `h` → `h` |
| `hpp.svg` | `hpp`、`hh`、`hxx` → `hpp` |
| `json.svg` | `json` → `json` |
| `yaml.svg` | `yaml`、`yml` → `yaml` |
| `markdown.svg` | `md`、`markdown` → `markdown` |
| `console.svg` | `sh`、`bash`、`zsh` → `console`（上游扩展名映射） |
| `toml.svg` | `toml` → `toml` |
| `settings.svg` | `ini`、`cfg`、`conf`、`properties`（及配置入口标签）→ `settings` |
| `log.svg` | `log` / 日志文件 → `log` |
| `document.svg` | `txt` → `document` |
| `readme.svg` | `README*` 名称 → `readme` |
| `file.svg` | 未知扩展名 / 二进制 / 符号链接 / 无可识别类型 → `file`（通用文件） |

## 升级纪律

1. 只取上游 `icons/` 下的原样 SVG；版本升级时整文件替换本目录子集，并同一次提交更新上表、
   版本号、发布物 SHA-256 与取用日期。
2. 映射改动只改 `strategyFileIcons.ts` 一处；`__tests__/strategyFileIcons.spec.ts` 的图标名册
   测试会校验映射目标与目录中的 SVG 一一对应、`LICENSE` / 本文件在位、SVG 为真实着色（非
   `currentColor`）且无外部网络引用。
3. 不新增运行时依赖：SVG 由 Vite 从 `public/` 直出（`/icons/material/<id>.svg`），无构建期或
   运行期远程请求。
4. 本目录资产登记在根 `THIRD_PARTY_NOTICES.md`（「随源码入库」类）。

## 取用命令（可复算）

```bash
curl -sSL -o /tmp/material-icon-theme-5.42.0.tgz \
  https://registry.npmjs.org/material-icon-theme/-/material-icon-theme-5.42.0.tgz
sha256sum /tmp/material-icon-theme-5.42.0.tgz   # 应等于上表「发布物 SHA-256」
tar -xzf /tmp/material-icon-theme-5.42.0.tgz -C /tmp package/LICENSE package/icons
# 从 /tmp/package/icons 原样复制上表 15 个 SVG，并把 LICENSE 复制到本目录
```

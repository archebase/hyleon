# 生成物（duckdb-gen）

本目录全部提交，Pages 构建只依赖 Node，不需要 C++ 构建、数据库 checkout 或网络。

## 目录

| 路径 | 内容 | 生成方式 |
| --- | --- | --- |
| `duckdb/inventory.json` | 35 个顶层 Statement 备选、48 个生成语句页（参数/示例/限制/相关链接）、17 个手写页映射、分类、快照状态与缺口 | `node reference-manual/site/scripts/build-inventory.mjs` |
| `duckdb/functions-snapshot.json` | 函数快照（status=ok，function_count 与数组长度一致） | 验证环境导出（task-16 维护） |
| `duckdb/function-examples.json` | 每个函数名的实测示例与输出（`status=ok` / `needs-input`）；输出按 `psql -X -P pager=off` 默认对齐形态捕获并去掉行尾空白 | `node reference-manual/site/scripts/build-function-examples.mjs --server host:port`（`verify-function-examples.mjs` 复验） |
| `duckdb/settings-snapshot.json` | 配置快照（status=ok，setting_count 与数组长度一致） | 验证环境导出（task-16 维护） |
| `duckdb/grammar/*.ebnf` | 每个生成页一条 clause 级 ISO EBNF（根产生式 + `_common.ebnf` 占位符） | 见下方“语法刷新” |
| `duckdb/diagrams/*.svg` | 每个生成页 light/dark 语法图 | 同上 |
| `hyleon/grammar/*.ebnf` | 旧站 `research/sql-syntax/site/grammar/*.ebnf` 原样复制 | 迁移时复制 |
| `hyleon/diagrams/*.svg` | 旧站 `site/public/diagrams/*.svg` 原样复制 | 迁移时复制 |
| `hyleon/inventory.json` | 17 个手写页映射、grammar/diagram 文件清单 | `build-inventory.mjs` |
| `pages/zh/...`、`pages/en/...` | 生成页 MDX（中文/英文同路径） | `node reference-manual/site/scripts/generate-duckdb-pages.mjs` |
| `verification.json` | 全部示例的 psql 执行结果（task-16 的 `verify-examples.mjs` 写入） | 验证环境 |

## 生成页内容

每个 tier B 页面固定结构：语法图 → 语法摘要（含 EBNF）→ 参数表（来自 grammar 子规则）→
描述 → 常见场景与示例（```sql 块）→ 限制与错误 → 相关链接。

- 示例执行契约：`analytics` fixture + `analytics.public.events`；每页开头重置，页内按顺序执行。
- 会破坏共享实例的语句用 `-- verify: skip` 标记，不执行；`CHECKPOINT` 已由服务端拒绝（返回 `0A000`），不再需要这种标记，示例按普通错误分支执行并核对。
- 语法本身不支持、或服务端明确报“未实现”的语句，示例用 `-- ERROR:` 标预期失败。
- 产品口径：生成页不出现底层引擎名，也不渲染 origin/support badge；来源信息只保留在
  `_meta/*.yaml` 与 `inventory.json` 内部字段里。
- 函数页（`functions-and-operators/*`）的示例输出来自 `function-examples.json`，与手写页一样
  采用 `psql -X -P pager=off` 默认输出的对齐表格（表头、分隔线、数据行与 `(N rows)`），
  逐行去掉行尾空白；`generate-functions-pages.mjs` 只渲染这份数据，不重新执行示例。
- `build-function-examples.mjs` 的 `CURATED_EXAMPLES` 给需要前置文件、枚举、序列或子查询参数的
  函数名提供确定性示例。采集前它会在 `/tmp/hyleon-example/functions/` 写入示例用的输入文件与录制
  （CSV、JSON、NDJSON、Parquet、MCAP，以及从仓库媒体样例复制过来的 H.264/fMP4 文件），并在实例里
  准备 `analytics.public.events_seq`、`mood` 枚举与 `analytics.public.events` 小表
  （`id`、`label`、`embedding FLOAT[2]`、`text` 两行）。函数页里出现的 `/tmp/hyleon-example/functions/...`
  路径就是采集时的路径，读者准备好同样的文件后可逐字执行。
- `analytics.public.events` 小表供 `query_table`、`lance_vector_search`、`lance_fts` 与
  `lance_hybrid_search` 的确定性示例读取；表由 `CURATED_SETUP_SQL` 每次采集前删除重建。`segment_frames`
  用子查询里的合成帧表，不依赖额外文件。
- 语法图宽度：大部分根图 <800px；`update`/`delete`/`insert` 的 RETURNING 列、
  `call`/`execute` 的参数列表在 DuckDB grammar 里内联在同一 production，拆 clause 会改变
  grammar 结构，页面按横向滚动处理。

## 事实源

- 语法 pin：`d54cbbe3df17e8e5ce68312f483b4155836112aa`，
  `src/include/duckdb/parser/peg/inlined_grammar.gram`（2409 行）。
- 页面映射与人工注解：`reference-manual/content/_meta/duckdb-statements.yaml`、
  `duckdb-annotations.yaml`、`hyleon-statements.yaml`、`coverage-allowlist.yaml`。
- tier A 页面（17 个手写页）由内容任务编写，本目录只登记映射并复制 grammar/diagram，不生成页面。

## 语法刷新（pin 变化时）

Phase 2 的 grammar 生成仍是一次性脚本（/tmp，未入仓库）；建议把下列步骤折进
`build-inventory.mjs --from-peg <vendor/duckdb>`，让 CI 在 vendor 可用时自动检查漂移：

1. 从 pin 下载 `src/parser/peg/grammar/**` 与 `src/include/duckdb/parser/peg/inlined_grammar.gram`。
2. 用旧 extractor（`research/sql-syntax/proto/extract/extract_grammar.py`）解析合并语法，按
   `duckdb-statements.yaml` 的 `root_expression` 渲染 clause 级 ISO EBNF：
   - 根产生式 = 页面 id 的 snake_case；`depth`/`box` 控制展开层级与折叠的规则；
   - 叶子规则（纯关键字、闭包字面量 ≤ 8）内联；`Identifier`/`Expression`/`Type` 等映射到
     `_common.ebnf` 的 special sequence；
   - 文件头注释记录 `page:` 与 `form:`，`build-inventory.mjs` 直接读取。
3. 用旧站 renderer 的 `ebnf2railroad` 生成 light/dark SVG（site-build 的
   `render-diagrams.mjs` 在构建时从 grammar 重新生成到 `public/diagrams`）。
4. 刷新 inventory 与页面：`build-inventory.mjs`、`generate-duckdb-pages.mjs`。
5. `check-coverage.mjs` 必须通过；`--check` 用于 CI 漂移检测。

## 生成约束

- 确定性：无时间戳、无网络、文件排序固定；同一输入逐字节一致。
- 不编造内容：函数/配置快照来自验证环境；示例必须执行过或标注预期失败/跳过原因。
- tier A 页面路径不能出现在 `pages/` 下；`check-coverage.mjs` 会拦截。

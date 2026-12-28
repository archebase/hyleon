# Hyleon Reference Manual

正式的产品参考手册，结构对齐 PostgreSQL 手册：Preface / Tutorial / SQL Language / Administration / Clients / Internals / Appendixes。

## 内容位置

- `reference-manual/content/zh/`：简体中文页面（root locale）
- `reference-manual/content/en/`：英文页面（`/en/` 前缀）
- `reference-manual/content/_meta/`：导航、来源标记、DuckDB 语句分类、人工注解
- `reference-manual/content/_generated/`：生成物（语句清单、EBNF、SVG、DuckDB 快照），必须提交
- `reference-manual/site/`：Astro Starlight 站点与构建脚本

## 写作规则

- 一条语句 / 一个章节一页；SQL Language 是 SQL Reference。
- 语句页固定结构：语法（图 + EBNF + 形式表）→ 参数 → 描述 → 常见场景 → 限制 → 相关。
- 语句页的顺序与分组以 `_meta/statement-order.yaml` 为准：DDL 按对象层次（数据库 → schema → 表 → 生命周期 → 索引 → 视图 → 序列 → 其他对象，组内按建立 → 修改 → 删除），DML 先读后写（SELECT → INSERT → UPDATE → DELETE → MERGE INTO → TRUNCATE），其他语句按用途分组。侧栏分组、生成页的 `sidebar.order` 与语句索引都读这一份文件；新增或调整语句页时先改它，再同步概览页的分组表。
- 每个 SQL 块前用 1–3 句说明“要做什么、前提是什么”，再接 SQL。
- 示例按覆盖度组织：正常路径、每个参数 / 选项组合、错误分支；不按固定条数凑数。
- 错误示例带 `-- ERROR:` 与 SQLSTATE，文本以源码 / regress / 实际执行为准。
- 示例统一使用 `analytics`、`analytics.public.events`、`events_idx`。
- 中文和英文都是原生语言，独立编写；同一页面在两边的路径与文件名一致。

## 来源标记

页面 frontmatter：

```yaml
reference:
  origin: hyleon | hyleon-override | duckdb | postgres-compat | unsupported
  support: full | partial | extension | unsupported
  chapter: sql-language.ddl
```

## 构建

```bash
cd reference-manual/site
npm install
npm run build       # 生成 DuckDB 页面 + 合并 zh/en + Astro 构建
npm run preview     # 本地预览 dist/
```

## 版本

对外只展示 `latest` 与构建时的 commit 短 hash；DuckDB pin 只记录在生成物与本文档中，不对外展示。

## 验证

- 所有示例在从 `origin/main` 新建的独立 worktree 构建出的 hyleon-server 上执行。
- `npm run check` 校验生成物漂移、覆盖率、双语配对、链接。
- 文档构建与 Pages 发布见 `reference-manual/site/README.md` 与 `.github/workflows/docs.yml`。

// @ts-check
import fs from "node:fs";
import path from "node:path";
import { defineConfig } from "astro/config";
import starlight from "@astrojs/starlight";
import starlightLinksValidator from "starlight-links-validator";
import { satteri } from "@astrojs/markdown-satteri";
import { basePath, contentDir, docsRoot } from "./scripts/lib/content.mjs";
import { parse as parseYaml } from "yaml";
import { readManual } from "./scripts/lib/manual.mjs";
import { compactAnchorIcons } from "./scripts/lib/compact-anchor-icons.mjs";
import { collectedSidebarTrees } from "./src/components/sidebar-data.mjs";

/**
 * Post-starlight Markdown compaction. The plugin list is appended after Starlight has
 * registered its own hast plugins, so `compactAnchorIcons` sees the heading anchors that
 * Starlight's `starlight-autolink-headings` just produced (see the plugin's comment for
 * the size reason).
 */
const markdownCompaction = () => ({
  name: "reference-markdown-compaction",
  hooks: {
    "astro:config:setup": ({ config }) => {
      config.markdown.processor?.options?.hastPlugins?.push(compactAnchorIcons());
    },
  },
});

/**
 * Writes `sidebar-tree.json` (root English locale) and `zh/sidebar-tree.json` once per build: the
 * sidebar tree is identical on every page of a locale (only `aria-current` differs), so
 * Sidebar.astro serializes it on its first render per locale and the client script
 * rebuilds the same DOM from this shared, cached asset. See src/components/SidebarTree.astro
 * for the markup it reproduces.
 */
const sidebarTreeAsset = () => ({
  name: "reference-sidebar-tree",
  hooks: {
    "astro:build:done": ({ dir }) => {
      const trees = collectedSidebarTrees();
      if (!trees) return;
      for (const [key, tree] of Object.entries(trees)) {
        const target = key === "root" ? new URL("sidebar-tree.json", dir) : new URL(key + "/sidebar-tree.json", dir);
        fs.mkdirSync(path.dirname(target.pathname), { recursive: true });
        fs.writeFileSync(target, JSON.stringify(tree) + "\n");
      }
    },
  },
});

const base = basePath();
const manual = readManual();
const site = process.env.REFERENCE_SITE_URL || "http://localhost:4322";

// The sidebar is derived from the prepared content tree (src/content/docs), which
// prepare-content.mjs generates before every build. Pages that do not exist yet are
// simply omitted, so the site still builds while content is being written.
const pageExists = (rel) =>
  fs.existsSync(path.join(contentDir, rel + ".mdx")) || fs.existsSync(path.join(contentDir, rel + ".md"));
const dirExists = (rel) => fs.existsSync(path.join(contentDir, rel));

/** Sidebar item that takes its label from the page frontmatter title. */
const page = (rel) => {
  if (!pageExists(rel)) return null;
  return { slug: rel.replace(/\/index$/, "") };
};

const group = (labelZh, labelEn, items) => {
  const present = items.filter(Boolean);
  if (present.length === 0) return null;
  return { label: labelEn, translations: { "zh-CN": labelZh }, items: present };
};

/** Group whose entries are every page below a content directory. */
const autogroup = (labelZh, labelEn, directory) => {
  if (!dirExists(directory)) return null;
  return {
    label: labelEn,
    translations: { "zh-CN": labelZh },
    items: [{ autogenerate: { directory } }],
  };
};

const chapterGroup = (chapter) => {
  if (!dirExists(chapter.id)) return null;
  return {
    label: chapter.label_en,
    translations: { "zh-CN": chapter.label_zh },
    items: [{ autogenerate: { directory: chapter.id } }],
  };
};

/**
 * Function categories come from reference_manual/content/_meta/functions.yaml (order + zh/en labels);
 * adding a category there must be enough to update the sidebar, so nothing is hardcoded.
 * Falls back to scanning the generated pages when the meta file is unavailable.
 */
function readFunctionCategories() {
  const file = path.join(docsRoot, "_meta", "functions.yaml");
  const categories = [];
  if (fs.existsSync(file)) {
    const text = fs.readFileSync(file, "utf8");
    const blocks = text.split(/\n(?=  - id:\s*)/).filter((block) => /^  - id:\s*/.test(block));
    for (const block of blocks) {
      const id = /^  - id:\s*(\S+)/m.exec(block)?.[1];
      if (!id) continue;
      const order = Number(/^\s+order:\s*(\d+)/m.exec(block)?.[1] ?? 999);
      const titleZh = /^\s+title_zh:\s*(.+)$/m.exec(block)?.[1]?.trim().replace(/^["']|["']$/g, "");
      const titleEn = /^\s+title_en:\s*(.+)$/m.exec(block)?.[1]?.trim().replace(/^["']|["']$/g, "");
      const rel = "sql-language/functions-and-operators/" + id;
      if (!pageExists(rel)) continue;
      categories.push({ id, rel, order, titleZh: titleZh ?? id, titleEn: titleEn ?? id });
    }
  }
  if (categories.length > 0) return categories.sort((a, b) => a.order - b.order);
  const dir = path.join(contentDir, "sql-language/functions-and-operators");
  if (!fs.existsSync(dir)) return [];
  return fs
    .readdirSync(dir)
    .filter((name) => name.endsWith(".mdx") && !["index.mdx", "function-index.mdx"].includes(name))
    .map((name) => ({ id: name.replace(/\.mdx$/, ""), rel: "sql-language/functions-and-operators/" + name.replace(/\.mdx$/, ""), order: 500, titleZh: name, titleEn: name }))
    .sort((a, b) => a.id.localeCompare(b.id));
}


/**
 * Statement chapters (DDL, DML, other statements) are ordered and grouped by
 * reference_manual/content/_meta/statement-order.yaml: the sidebar groups, the generated
 * page order and the appendix statement index all read that one file.
 */
function readStatementOrder() {
  const file = path.join(docsRoot, "_meta", "statement-order.yaml");
  if (!fs.existsSync(file)) return [];
  return parseYaml(fs.readFileSync(file, "utf8")).chapters || [];
}

const statementOrder = readStatementOrder();

/** One statement chapter: overview page first, then its ordered purpose groups. */
const statementChapter = (id) => {
  const chapter = statementOrder.find((entry) => entry.id === id);
  if (!chapter) return [];
  const overview = page(chapter.dir + "/index");
  const groups = (chapter.groups || []).map((entry) =>
    group(
      entry.zh,
      entry.en,
      (entry.pages || []).map((pageId) => page(chapter.dir + "/" + pageId))
    )
  );
  const items = [overview, ...groups].filter(Boolean);
  if (items.length === 0) return [];
  return [group(chapter.zh, chapter.en, items)];
};

const sqlLanguage = () => {
  const items = [
    page("sql-language/index"),
    page("sql-language/data-types"),
    group("查询与建模", "Querying and modeling", [
      page("sql-language/guides/index"),
      page("sql-language/guides/databases"),
      page("sql-language/guides/databases-lifecycle"),
      page("sql-language/guides/tables-and-queries"),
      page("sql-language/guides/import-and-export"),
      page("sql-language/guides/copy-formats-and-semi-structured-data"),
      page("sql-language/guides/object-storage"),
      page("sql-language/guides/remote-catalogs"),
      page("sql-language/guides/external-resources-and-connections"),
      page("sql-language/guides/query-files-directly"),
      page("sql-language/guides/vector-search"),
      page("sql-language/guides/full-text-and-hybrid-search"),
      page("sql-language/guides/next-steps"),
      page("sql-language/how-sql-executes"),
      page("sql-language/data-modeling"),
      page("sql-language/guides/schema-and-types"),
      page("sql-language/guides/constraints"),
      page("sql-language/guides/data-modification"),
      page("sql-language/guides/sequences"),
      page("sql-language/guides/indexes"),
      page("sql-language/guides/compound-types-and-datetime"),
      page("sql-language/guides/aggregation-and-window"),
      page("sql-language/guides/time-series"),
      page("sql-language/guides/sensor-series-quality-rules"),
      page("sql-language/guides/extensions-and-udf"),
      page("sql-language/guides/extension-state-and-settings"),
      page("sql-language/guides/session-settings-and-statements"),
      page("sql-language/guides/temporary-objects"),
      page("sql-language/guides/advanced-query-constructs"),
      page("sql-language/guides/dataset-tuning-settings"),
      page("sql-language/guides/server-configuration"),
      page("sql-language/guides/connection-limits-and-timeouts"),
      page("sql-language/guides/sql-settings"),
      page("sql-language/guides/access-control-and-config-lock"),
      page("sql-language/guides/multi-tenant-isolation"),
      page("sql-language/guides/data-maintenance"),
      page("sql-language/guides/schemas-and-objects"),
      page("sql-language/guides/views-and-view-definitions"),
      page("sql-language/guides/object-dependencies"),
      page("sql-language/guides/object-dependencies-and-renames"),
      page("sql-language/guides/transaction-snapshots-and-conflicts"),
      page("sql-language/guides/transaction-scoped-session-settings"),
      page("sql-language/guides/primary-key-tables-and-concurrency"),
      page("sql-language/guides/schema-evolution"),
      page("sql-language/guides/column-definitions"),
      page("sql-language/guides/secrets-and-credentials"),
      page("sql-language/guides/variant-type"),
      page("sql-language/guides/robotics-export-formats"),
      page("sql-language/guides/query-result-export-formats"),
      page("sql-language/guides/binary-copy"),
      page("sql-language/guides/binary-result-format"),
      page("sql-language/guides/object-inspection"),
      page("sql-language/guides/json-lists-and-structs"),
      page("sql-language/guides/macros"),
      page("sql-language/guides/dataset-files-and-lifecycle"),
      page("sql-language/guides/built-in-extensions-and-functions"),
      page("sql-language/guides/function-library-and-udf"),
      page("sql-language/guides/temp-directory-and-memory"),
      page("sql-language/guides/session-context"),
      page("sql-language/guides/pragma-statements"),
      page("sql-language/guides/query-profiling-and-logging"),
      page("sql-language/query-patterns"),
      page("sql-language/guides/explain-and-performance"),
      page("sql-language/guides/explain-options-and-formats"),
      page("sql-language/query-tuning"),
      page("sql-language/guides/transactions"),
      page("sql-language/guides/read-only-operations"),
      page("sql-language/guides/operators"),
      page("sql-language/guides/null-semantics"),
      page("sql-language/guides/sorting-and-pagination"),
      page("sql-language/guides/joins-set-operations-and-subqueries"),
      page("sql-language/guides/select-clause-forms"),
      page("sql-language/guides/cte-values-and-derived-tables"),
      page("sql-language/guides/partitioned-tables"),
      page("sql-language/guides/schema-lifecycle"),
      page("sql-language/guides/system-information-functions"),
      page("sql-language/guides/catalog-and-schema-views"),
      page("sql-language/guides/browsing-the-metadata-store"),
      page("sql-language/guides/registration-types-and-oid-resolution"),
      page("sql-language/guides/operational-recovery"),
      page("sql-language/guides/write-path-walkthrough"),
      page("sql-language/guides/time-travel-queries"),
      page("sql-language/guides/user-defined-types"),
      page("sql-language/guides/transaction-gc-and-retention"),
      page("sql-language/guides/database-copy"),
      page("sql-language/guides/export-import-database"),
      page("sql-language/guides/merge-source-matching"),
      page("sql-language/guides/buffered-writes-and-memwal"),
      page("sql-language/guides/vector-index-types-and-quantization"),
      page("sql-language/guides/algorithm-gateway-and-execute-job"),
      page("sql-language/psql-output-patterns"),
      page("sql-language/statement-output-reference"),
    ]),
    group("函数与运算符", "Functions and operators", [
      page("sql-language/functions-and-operators/index"),
      autogroup("UDF", "UDF", "sql-language/functions-and-operators/udf"),
      ...readFunctionCategories().map((category) =>
        pageExists(category.rel)
          ? { label: category.titleEn, translations: { "zh-CN": category.titleZh }, slug: category.rel }
          : null
      ),
    ]),
    group("函数指南", "Function guides", [
      page("sql-language/function-guides/index"),
      page("sql-language/function-guides/strings-regex-datetime"),
      page("sql-language/function-guides/json-and-lists"),
      page("sql-language/function-guides/domain-functions-media"),
      page("sql-language/function-guides/domain-functions-geometry"),
    ]),
    ...statementChapter("ddl"),
    ...statementChapter("dml"),
    group("检索", "Search", [
      page("sql-language/full-text-search"),
      page("sql-language/vector-search"),
      page("sql-language/hybrid-search"),
      page("sql-language/how-retrieval-works"),
    ]),
    ...statementChapter("other"),
  ].filter(Boolean);
  if (items.length === 0) return null;
  return {
    label: "SQL Language",
    translations: { "zh-CN": "SQL 语言" },
    items,
  };
};

/** Build the seven-part PostgreSQL-style sidebar in manual.yaml order. */
function buildSidebar() {
  const sidebar = [];
  for (const chapter of manual.chapters) {
    if (chapter.id === "sql-language") {
      const sql = sqlLanguage();
      if (sql) sidebar.push(sql);
      continue;
    }
    const item = chapterGroup(chapter);
    if (item) sidebar.push(item);
  }
  return sidebar;
}

// Groups are collapsed by default so a long manual does not bury the reader.
// Starlight still opens the groups that contain the current page, so the active
// chapter stays visible without expanding everything.
const collapseGroups = (items) =>
  items.map((item) => {
    if (!item || !Array.isArray(item.items)) return item;
    return { ...item, collapsed: true, items: collapseGroups(item.items) };
  });

export default defineConfig({
  site,
  base,
  // Scope component styles with a class (`astro-xxxxxxx`) instead of the default
  // `data-astro-cid-xxxxxxx="true"` attribute. Every page carries ~200 scoped selectors and
  // the class form is about 12 bytes shorter per element (see README, published artifact
  // size), recovering about 0.7 MiB of `dist` headroom without changing any rendering.
  scopedStyleStrategy: "class",
  devToolbar: { enabled: false },
  // Explicit satteri() so the compaction integration below can append to its hast plugin
  // list after Starlight has registered its own plugins (Astro's default is the same
  // processor, just constructed later).
  markdown: { processor: satteri() },
  integrations: [
    starlight({
      title: manual.title,
      description: "Hyleon product reference manual: SQL language, administration, clients, internals and appendixes for a Serverless Lakehouse for Multimodal AI.",
      defaultLocale: "root",
      // We ship our own src/pages/404.astro so there is exactly one /404 route.
      disable404Route: true,
      locales: {
        root: { label: "English", lang: "en" },
        zh: { label: "简体中文", lang: "zh-CN" },
      },
      customCss: ["./src/styles/custom.css", "./src/styles/code-tokens.css"],
      components: {
        Head: "./src/components/Head.astro",
        PageTitle: "./src/components/PageTitle.astro",
        Footer: "./src/components/Footer.astro",
        TableOfContents: "./src/components/TableOfContents.astro",
        Sidebar: "./src/components/Sidebar.astro",
      },
      plugins: [starlightLinksValidator()],
      sidebar: collapseGroups(buildSidebar()),
    }),
    // Must stay after starlight(): appends the heading-anchor compaction plugin.
    markdownCompaction(),
    sidebarTreeAsset(),
  ],
});

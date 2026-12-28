# Hyleon reference manual site

An Astro + Starlight site that combines `reference-manual/content/{zh,en}` and
`reference-manual/content/_generated/pages` into a static manual. The build output is published to GitHub Pages
at project path `/hyleon/`.

## Directory layout and generated files

```text
astro.config.mjs          Site config: title, base, seven-section navigation, component overrides
src/components/           Diagram, VersionLabel, PageTitle, Footer, TableOfContents, Sidebar, SidebarTree
src/content.config.ts     Starlight schema and reference frontmatter extensions
scripts/lib/              Shared path, parsing and link-rewriting utilities (content.mjs, manual.mjs)
scripts/
  prepare-content.mjs     Merge zh/en and _generated/pages into src/content/docs (gitignored)
  render-diagrams.mjs     Render light/dark SVGs into public/diagrams from _generated/*/grammar
  check-content.mjs       Bilingual pairing, link/image references, frontmatter and coverage checks
src/data/version.json     latest + commit (written by prepare-content, gitignored)
public/diagrams/          render-diagrams output (gitignored)
public/                   Fixed static files (icons)
```

`src/content/docs/`, `public/diagrams/` and `src/data/version.json` are generated files; do not edit
or commit them by hand.

## Commands

```bash
cd reference-manual/site
npm ci
REFERENCE_BASE=/ npm run dev        # Local development on port 4322
npm run content                     # Merge content only
npm run diagrams                    # Render syntax diagrams only
npm run check                       # Content checks without running Astro
REFERENCE_BASE=/ npm run build      # prebuild runs content/diagrams/check, then astro build
REFERENCE_BASE=/ npm run preview    # Preview dist/ on port 4322
```

The `prebuild` step of `npm run build` runs `content`, `diagrams` and `check` first, so running build
directly executes the full pipeline.

## Environment variables

| Variable | Default | Description |
| --- | --- | --- |
| `REFERENCE_BASE` | `/hyleon/` | Site deployment path. GitHub Pages uses project path `/hyleon/`; use `/` locally. |
| `REFERENCE_SITE_URL` | `http://localhost:4322` | Absolute site URL; GitHub Actions sets the site address. |
| `REFERENCE_DOCS_ROOT` | `<repo>/reference-manual/content` | Content root, used only to run the pipeline with test data. |

`prepare-content.mjs` adds the base prefix to links and images uniformly: pages write
`/sql-language/...` or `/diagrams/x.svg`, and a build under `/hyleon/` turns them into
`/hyleon/sql-language/...` and `/hyleon/diagrams/x.svg`. Content authors should write root-absolute
paths only and must not add `/hyleon` themselves.

## Navigation

The seven top-level sections come from `chapters` in `reference-manual/content/_meta/manual.yaml`, which defines
their order and Chinese/English labels. The groups under SQL Language are: overview, data types,
retrieval (full-text/vector/hybrid), functions and operators (including UDFs), DDL, DML and other
statements. Pages inside each group are generated automatically from directories, so DuckDB statement
pages in `_generated/pages` appear in the matching group directly; missing directories or pages are
omitted automatically and the site still builds.

## Sidebar rendering and published artifact size

The docs workflow copies the whole build output `dist` as the Pages artifact. The published site has a
hard **100 MiB (104,857,600 byte)** budget; when exceeded, the pages build job can look successful
while the hidden deploy step fails with `artifacts for pages are too large`. The manual now has more
than 520 pages, and the sidebar (251 links, 36 groups) appears on every page. It is the most repeated
block in the HTML, so size must be saved in repeated page chrome rather than prose.

### Sidebar component override

`Sidebar.astro` and `SidebarTree.astro`, together with `components.Sidebar` in `astro.config.mjs`,
override the Starlight sidebar. The server renders only an empty `<ul id="sl-sidebar-tree">`
placeholder, and a client script rebuilds the item tree from the shared `sidebar-tree.json`. The same
tree appears on every page (only `aria-current="page"` differs), so it is serialized once, shared
through one cache and no longer repeated as ~25 KB of navigation markup per page. Differences from the
built-in implementation:

- Sidebar items carry text directly without an extra `<span>` wrapper; group summaries keep only the
  group name and a collapse caret.
- The full `sl-sidebar-state-persist` / `sl-sidebar-restore` structure is preserved: `Sidebar.astro`
  numbers groups depth-first and writes the index into JSON (field `i`); the client rebuilds
  `<sl-sidebar-restore data-index>`, so collapse state and scroll position still restore from
  `sessionStorage`.
- `aria-current="page"`, expanding the group that contains the current page (`<details open>`) and
  `badge` rendering match the built-in implementation: the client script finds the current link by
  `location.pathname`, marks `aria-current` and opens its ancestor groups.
- Sidebar styles live in `.sidebar-content ...` rules in `src/styles/custom.css` rather than a
  component `<style>` block: component styles add an `astro-xxxx` scope class to every element, and
  250 sidebar items across 520 pages amount to several MiB of repeated markup.
- `astro.config.mjs` writes `sidebar-tree.json` from the `reference-sidebar-tree` integration in
  `astro:build:done`, using the `sidebar` data from the first render of `Sidebar.astro`;
  `sidebar-data.mjs` handles serialization and collection. Without JavaScript the sidebar is empty,
  while the main content (heading anchors, previous/next links and mobile table of contents) is
  unaffected.
- When changing the sidebar item structure, update both `build()` in `SidebarTree.astro` and
  serialization in `sidebar-data.mjs`, then verify one Chinese and one English page (link count, group
  count, current-page highlighting and expansion).

When changing the sidebar or page chrome (components repeated on every page, such as `Sidebar`,
`PageHeader` and `PageFrame`), follow these rules:

- Put repeated chrome styles in `custom.css` (scoped selectors such as `.sidebar-content`), not in a
  component `<style>` block.
- Do not add wrapper elements or inline icons to sidebar items for layout. The collapse caret is no
  longer one inline SVG per group; use `<span class="caret">` with one shared `mask` in `custom.css`
  (36 groups reference the same class, and the SVG appears once in the stylesheet). Handle new icons
  the same way; do not put an `<svg>` in every item.
- Account for page size when adding pages: each page carries roughly 60–120 KB of HTML chrome, so
  estimate `dist` growth at that scale.

### Code block and heading anchor compaction (2026-12-20)

Aside from the sidebar, the most repeated markup in the page body is in three areas: code token
highlighting and heading anchors. All three are compacted at render time without changing source files
or generated content:

- **Code token color classes** (`ec.config.mjs`): Expressive Code writes each token's two theme colors
  by default as `<span style="--0:#d6deeb;--1:#403f53">` (~38 bytes). The site has about 380,000 token
  spans and only 14 color pairs. The plugin replaces the style with a single-letter class name
  (`compactTokenClassNames()` sorts normalized style strings and assigns names in alphabetical order;
  class names go into `src/styles/code-tokens.css`). Color rules live in
  `src/styles/code-tokens.css`, enter the shared stylesheet through `customCss` and are referenced once
  per page. Shortening class names from 6 characters to 1 saves about 3.3 MiB across roughly 690,000
  token spans. `scripts/generate-code-tokens.mjs` generates the file: it renders all documentation
  code blocks with the same engine used for the build (Starlight theme +
  `applyStarlightUiThemeColors` + Expressive Code contrast adjustment) and collects the color pairs
  that actually occur, so theme or language changes cannot miss a rule. `check-content.mjs` runs it
  with `--check` to verify the file is current.
- **Heading anchor icon mask** (`scripts/lib/compact-anchor-icons.mjs`): Starlight inlines a 556-byte
  SVG anchor icon in every heading, about 11,700 occurrences or 6.5 MiB across the site. The satteri
  hast plugin removes the SVG and keeps `<span class="sl-anchor-icon has-icon">`; `custom.css` draws
  the same icon with one shared `mask` (the same technique as the sidebar caret). The plugin is
  attached in the `markdownCompaction()` integration in `astro.config.mjs` after `starlight()`, so it
  can see the anchor structure Starlight just generated. `markdown.processor` is set explicitly to
  `satteri()` so the plugin can be appended.
- **Copy button `data-code` payload** (`ec.config.mjs` + `Footer.astro`): the copy button's `data-code`
  attribute repeats the entire source (`\n` encoded as `\x7f`), about 3.2 MiB across the site. The
  plugin removes the attribute; a capture-phase `click` listener in `Footer.astro` reconstructs
  `dataset.code` from the `.ec-line` text inside `<pre><code>` at click time (removing the render-time
  blank `\n` per line). Expressive Code's own click handler still reads `dataset.code`, so the copied
  text is unchanged.

When changing these three areas:

- Generate color class names only through `compactTokenClassNames()`; do not hand-write them. After a
  theme change, rerun `node scripts/generate-code-tokens.mjs`.
- Keep the anchor icon in `custom.css` as a shared `mask` only; do not inline an `<svg>` in components
  or plugins.
- Do not write the `data-code` attribute back to copy buttons; the `Footer.astro` reconstruction
  depends on the `.ec-line` structure.

### Measured size (2026-12-20)

| Item | After coverage pass 2026-12-19 | After shared caret mask | After render compaction (this round) |
| --- | --- | --- | --- |
| `dist` total bytes | 93,861,362 (89.51 MiB) | 97,797,689 (93.27 MiB, including pages added later) | 83,079,698 (79.23 MiB) |
| HTML | 80.84 MiB | 84.03 MiB | 69.91 MiB |
| pagefind index | 7.43 MiB | 7.99 MiB | 8.07 MiB |
| Syntax diagrams | 0.91 MiB | 0.91 MiB | 0.91 MiB |
| Single-page sidebar markup (VACUUM page) | 39,753 | 30,573 | 30,573 |
| Headroom (100 MiB local limit) | — | 6.7 MiB | 20.77 MiB |

After the 2026-12-19 coverage pass, sidebar markup was about 39 KB per page; on 2026-12-20, replacing
one inline caret SVG per group with `<span class="caret">` plus one shared `mask` in `custom.css`
reduced it to about 30.6 KB per page (about 4.2 MiB saved across 541 pages). Sidebar markup now averages
about 32.6 KB per page, about 16.7 MiB across all pages; the median page is 138 KB, and the largest
function category page (`functions-and-operators/string`) is about 1.4 MB.

Measured on 2026-12-20 by enabling each compaction step on the same commit and running
`REFERENCE_BASE=/ npm run build` after each step: 94.46 MiB before compaction (85.14 MiB HTML),
88.30 MiB after token color classes, 82.21 MiB after the anchor icon mask, and 79.23 MiB after removing
copy-button `data-code`. The three steps saved 15.23 MiB and raised headroom from 5.54 MiB to
20.77 MiB. Removing `data-code` adds about 410 bytes of reconstruction script per page, still far less
than the 3.19 MiB saved.

After adding one Chinese and one English page of `sql-language/guides/browsing-the-metadata-store` on
2026-12-25 (about 562 lines and 17 SQL blocks each), a local build measured `dist` growing from
98.58 MiB to 98.86 MiB (1810 files, 84.93 MiB HTML, 12.59 MiB pagefind and 1.14 MiB headroom), about
0.28 MiB for the two pages. A nearby CI run produced 99.09 MiB with 0.91 MiB headroom and passed; adding
the two pages puts CI near 99.4 MiB, still under 100 MiB but with only about 0.6 MiB headroom. Measure
size before adding pages or index entries and compact first when approaching the limit.

On 2026-12-25, `astro.config.mjs` set `scopedStyleStrategy: "class"`: component scope styles change
from the default `data-astro-cid-xxxxxxxxxx="true"` (~30 bytes) to `class="astro-xxxxxxxx"` (~12
bytes). With about 200 scoped elements per page, this saves about 0.74 MiB across the site. On the same
commit, local `REFERENCE_BASE=/ npm run build` measured `dist` dropping from 99.32 MiB to 98.58 MiB
(HTML 85.42 → 84.69 MiB, headroom 0.68 → 1.42 MiB) with unchanged rendering. Remember to remeasure
size if reverting to the default. On 2026-12-25, token color class names changed from a 6-character
hash (`e` + first 5 sha1 characters) to single letters (`compactTokenClassNames()` assigns a–z, A–Z,
0–9 after sorting normalized style strings). About 690,000 token spans save 5 bytes each: local
`REFERENCE_BASE=/ npm run build` measured `dist` dropping from 99.35 MiB to 96.43 MiB (HTML 85.93 →
82.97 MiB, headroom 0.65 → 3.57 MiB). A nearby CI run measured 100.24 MiB, above the 100 MiB limit;
after compaction it returned below 100 MiB.

After changing the sidebar item tree to client-side reconstruction from `sidebar-tree.json` on
2026-12-23 (removing ~25 KB of navigation markup per page), local `REFERENCE_BASE=/ npm run build`
measured `dist` at 81.85 MiB (70.52 MiB HTML, 10.04 MiB pagefind, 0.91 MiB SVG), about 15.6 MiB less
than the previous version; with CI roughly 2.5–3 MiB larger, headroom was about 15 MiB.

Before the shared-mask change on 2026-12-20, a nearby CI run measured 99.60 MiB while local builds
measured 97.50 MiB, about 2.1 MiB more in CI; estimate CI headroom by subtracting 2–3 MiB from local
headroom. To change this number, run a local build first and measure `dist` directly:

```bash
cd reference-manual/site
REFERENCE_BASE=/ npm run build
du -sb dist
```

CI and local output sizes differ by about 2–3 MB because the images use different Node versions. When
headroom is below 5 MiB, treat the build as over the limit and reduce size before merging. After this
round headroom is 20.77 MiB, or roughly 17–19 MiB after allowing for CI's 2–3 MiB increase.

To reproduce the size accounting after these three compactions (from `reference-manual/site`):

```bash
node scripts/generate-code-tokens.mjs --check   # code-tokens.css is current
REFERENCE_BASE=/ npm run build                  # prebuild runs checks; postbuild measures dist and scans render payloads
node scripts/check-site-size.mjs --json         # machine-readable size breakdown
node scripts/check-render-payload.mjs           # 543 pages clean (all three payloads absent)
```

To verify that token color classes cover every class name actually emitted (after a build, with `node`):
read the `span.e<5 characters>` rule set from `dist/_astro/*.css`, then scan every `<span class="e…">` in
`dist/**/*.html`; the difference must be empty, and inline `<span style="--0:` must count 0. The
copy-button reconstruction script joins each `.ec-line` `textContent` line after stripping trailing
`\n` with `\n`; it must match the original `data-code` (`\x7f` restored to `\n`) byte for byte. This round
compared 139 code blocks across 3 pages and found all identical.

### Size guard scripts

`scripts/check-site-size.mjs` runs in `postbuild`: `npm run build` measures `dist` once after `astro build`
and fails above 100 MiB with the breakdown and limit, printing a warning when headroom is below 5 MiB.
An over-limit build therefore reports clearly in the page build job log instead of waiting for a hidden
platform deploy task to fail. The script can also run alone:

```bash
node scripts/check-site-size.mjs                 # default dist, 100 MiB
node scripts/check-site-size.mjs --json          # machine-readable output
node scripts/check-site-size.mjs --limit-mb 90    # try a different limit
node scripts/check-site-size.mjs --warn-only      # warn without failing
```

| Option / environment variable | Default | Description |
| --- | --- | --- |
| `--dir <path>` | `dist` | Build directory to measure (relative to `reference-manual/site`) |
| `--limit-mb <n>` / `REFERENCE_SITE_SIZE_LIMIT_MB` | `100` | Artifact limit in MiB |
| `--warn-mb <n>` / `REFERENCE_SITE_SIZE_WARN_MB` | `5` | Warn when headroom is below this value |
| `--warn-only` | off | Warn but return 0 when over the limit |
| `--json` | off | Output JSON (total, HTML, pagefind, SVG, headroom) |

The script reads `dist` only and modifies no files; the `cp -r dist public` step in the pages workflow
measures the same directory.

`postbuild` also runs `scripts/check-render-payload.mjs`: it scans built HTML and fails if inline token
styles, one inline anchor SVG per heading or copy-button `data-code` returns (see "Code block and
heading anchor compaction"). It reads `dist` only and can also run alone:

```bash
node scripts/check-render-payload.mjs            # scan dist by default
node scripts/check-render-payload.mjs --dir out   # specify a directory
```

### Do not do these

- Do not disable pagefind, remove prose examples or trim pages to save size; page content and search
  are part of the product.
- Do not switch the whole-site sidebar to a client-side JSON fetch: the first render would have no
  sidebar, and offline or no-script environments would not work.
- Do not change the artifact rules in `.github/workflows/docs.yml` or relax CI; solve size problems on
  the site side.
- Do not add component-level `<style>` to chrome components repeated on every page; that is the fastest
  way for size to regress.

## Version and source markers

- `VersionLabel`: each page shows `latest · <short commit hash> · <build date>` once at the **bottom of
  the footer** (rendered by `src/components/Footer.astro` overriding Starlight's Footer, including the
  splash page); the commit comes from `CI_COMMIT_SHORT_SHA` locally from `git rev-parse --short HEAD`.
  The header contains only the title.
- `OriginBadge`: reads frontmatter `reference.origin` / `reference.support` and renders "Hyleon /
  Hyleon rewrite / DuckDB / PostgreSQL compatibility / unsupported" plus the support level; English
  pages switch to English labels automatically.

## Content checks

`check-content.mjs` runs before Astro build:

1. Bilingual pairing: pages present in zh but not en, or vice versa, fail immediately.
2. Links and static assets: Markdown links and site paths in `src=` / `href=` must resolve to a page or
   a `public/` file.
3. Frontmatter: `title` is required; `reference.origin` / `support` must use allowed enum values.
4. Generated-file drift: `scripts/build-inventory.mjs --check`,
   `scripts/generate-duckdb-pages.mjs --check`, `scripts/check-coverage.mjs`,
   `scripts/check-functions.mjs` and `scripts/generate-code-tokens.mjs --check` (provided by the
   generator owner and run when present).
5. Missing generated output only warns (for example, Phase 1 without `_generated/pages`).

During the Astro build, `starlight-links-validator` also checks rendered internal links.

## 404 and mobile

- 404: Starlight's built-in 404 route is disabled (`disable404Route: true`), and
  `src/pages/404.astro` provides the only /404 page, removing duplicate-route warnings from the build.
- Syntax diagrams: on narrow screens (≤50em), keep the SVG's original width and let the card scroll
  horizontally (`overflow-x: auto`), showing the hint "slide right to see the full diagram"; on wide
  screens scale to the prose width. Do not use `max-width:100%` to squeeze long statement diagrams on
  small screens; the text becomes unreadably small.

## Component overrides

The override components named in `components` in `astro.config.mjs` all live in `src/components/`:

| Component | Override | Role and constraints |
| --- | --- | --- |
| `PageTitle.astro` | `PageTitle` | Renders only `<h1>`; the version line is placed in the footer to avoid repeating it at the top of every page |
| `Footer.astro` | `Footer` | Keeps edit links, update time and previous/next links, then appends `VersionLabel`; the splash page also shows the version line; the inline capture-phase `click` listener reconstructs `data-code` for copy buttons (see "Code block and heading anchor compaction") |
| `VersionLabel.astro` | — | Reads `src/data/version.json` and shows `latest · <commit> · <date>` in the footer |
| `TableOfContents.astro` | `TableOfContents` | Page table of contents; highlights the current section while scrolling on desktop and follows the page language |
| `TocList.astro` | — | Recursive list rendering for `TableOfContents` |
| `Sidebar.astro` | `Sidebar` | Sidebar shell: state-persistence wrapper plus mobile menu footer; collects the sidebar tree on first render; see "Sidebar rendering and published artifact size" |
| `SidebarTree.astro` | — | Sidebar item tree placeholder and client reconstruction script: rebuilds compact markup from `sidebar-tree.json`, collapse state, `aria-current` and state indexes |
| `sidebar-data.mjs` | — | Serializes the sidebar tree (`sidebar-tree.json`) and collects it during build |
| `Diagram.astro` | — | Syntax diagram block: light/dark SVG switching and the narrow-screen horizontal scroll hint |

- Override components change rendering only, not Starlight routes, content collections or translation
  keys. For copy, use `Astro.locals.t()` or select language by `Astro.currentLocale`.
- Override components do not read prose content; content rules remain defined by
  `reference-manual/content/README.md` and the writing conventions.
- Do not add `<style>` inside chrome components repeated on every page (sidebar, header, footer); put
  styles in `src/styles/custom.css` and account for size as described in "Sidebar rendering and
  published artifact size".
- After changing an override component, run a full build, confirm `check-content`,
  `check-output-format` and `starlight-links-validator` pass, and check rendering on one Chinese and
  one English page.

## Script list

| Script | Purpose |
| --- | --- |
| `prepare-content.mjs` | Merge zh/en and generated pages into `src/content/docs` and write `src/data/version.json` |
| `render-diagrams.mjs` | Render light/dark SVGs into `public/diagrams` from `_generated/*/grammar` |
| `check-content.mjs` | Bilingual pairing, links, frontmatter, generated drift, coverage and runtime parameter checks |
| `check-output-format.mjs` | Output block format of hand-written pages (trailing spaces, row count, column count, error prefix) |
| `check-product-docs.mjs` | Product wording: reject engine names, internal paths and pipeline vocabulary |
| `check-coverage.mjs` | Coverage of the statement and hand-written page mapping |
| `check-functions.mjs` | Consistency between function pages, snapshots and example coverage |
| `build-inventory.mjs` | Generate `_generated/duckdb/inventory.json` and `_generated/hyleon/inventory.json` |
| `generate-duckdb-pages.mjs` | Generate DuckDB statement pages, function indexes and overview |
| `generate-functions-pages.mjs` | Generate function category pages and function indexes |
| `generate-appendix-indexes.mjs` | Generate appendix index pages (statements, functions, configuration and so on) |
| `generate-code-tokens.mjs` | Generate `src/styles/code-tokens.css` (code block token color classes); `--check` for drift checks |
| `check-render-payload.mjs` | Post-build guard: inline token styles, inline anchor SVGs and copy-button `data-code` must not return |
| `build-functions.mjs` / `build-function-examples.mjs` | Build function page inputs from function snapshots and measured data |
| `verify-examples.mjs` / `verify-function-examples.mjs` | Run examples against a verification instance, compare output and write `verification.json` |
| `lib/` | Shared path, content parsing and link rewriting utilities; `lib/code-tokens.mjs` manages color class names, and `lib/compact-anchor-icons.mjs` is the heading anchor compaction plugin |

## Render-time processing (without changing prose)

- **Verification directives**: `prepare-content.mjs` removes lines starting with `-- verify:` inside code
  blocks from the rendered copy (source files keep them for `verify-examples`); these lines must not
  appear in build output.
- **Function entry anchors** (generated by `generate-functions-pages.mjs`): function pages use one H3
  per function name. Each entry carries an invisible alias anchor `<a id="fn-<slug>">` before its
  heading, so `#fn-<name>` deep links work; `appendixes/function-index` is a category-grouped link index
  (pointing to `#fn-<name>` on category pages) instead of an oversized table of contents.
- **Navigation**: pages under `appendixes` (including capability-matrix and migration-guide) are
  generated into the sidebar from the directory rather than hard-coded in configuration. The sidebar
  order and Chinese/English labels of function category pages (currently 17 categories) come from
  `categories` in `reference-manual/content/_meta/functions.yaml`; adding a category only requires changing the
  metadata.

## Output block checks

`check-output-format.mjs` runs in `npm run check` and checks only output blocks in hand-written pages:
trailing whitespace, tabs, missing table rows, mismatched header/separator column counts, query results
mixed into syntax blocks, and error lines carrying the `psql:<stdin>` prefix. Rules and examples are in
`reference-manual/content/*/appendixes/output-format.mdx`, and writing conventions are in
`reference-manual/content/*/preface/conventions.mdx`. Generated pages are outside the check and rely on the
generator for formatting.

## Product wording (important)

Public pages describe only Hyleon behavior, omit the underlying execution engine name and do not render
source/support badges. The frontmatter `reference` field is internal maintenance metadata only (used by
generators and coverage checks); site components do not read it. `scripts/check-content.mjs` scans page
prose for engine names and badge markers (fails by default; local experiments can allow it with
`REFERENCE_ALLOW_ENGINE_WORDING=1`).

## CI

`.github/workflows/docs.yml` builds this site with `npm ci && npm run build`, sets
`REFERENCE_BASE=/hyleon/` to produce `dist` and uploads it as the Pages artifact. Pushes to the main
branch and manual runs deploy it to GitHub Pages.

The workflow pins Node 24 and runs site build and checks from `reference-manual/site`.

## Function reference page size (evaluation, updated 2026-12-19)

Function category pages are generated; the largest, `functions-and-operators/string`, has about 1.38 MB
of built HTML, while `collection`/`aggregation` are about 0.55–0.63 MB and `numeric`/`datetime` about
0.40 MB. On 2026-12-19 the site had 521 pages; Astro build took about 22 seconds and `dist` was
89.5 MiB (80.8 MiB HTML, 7.4 MiB pagefind and 0.9 MiB syntax diagrams). Mobile tables scroll
horizontally inside Starlight's scroll container, with no page-level horizontal overflow.

For readability, 1,191 lines without groups or anchors (only 8 table-of-contents entries) is long. This
round does not add collapsible groups or pagination: the user did not request them, `<details>`
grouping changes content, and client-side filtering or pagination adds JavaScript. If this is needed
later, the lowest-cost option is content-level grouping by function prefix with subheadings (a
generator template change), followed by a render-time filter box.

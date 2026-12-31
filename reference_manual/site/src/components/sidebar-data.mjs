// Shared sidebar serialization for the client-rendered navigation.
//
// Starlight writes the whole navigation tree into every page (about 25 KB of markup per
// page, ~14 MB across the manual) and only the `aria-current` attribute differs between
// pages. The tree is serialized once per locale into `sidebar-tree.json` (English root)
// and `zh/sidebar-tree.json` (Chinese), shared cached assets under the site root, and rebuilt
// in the browser by the script in SidebarTree.astro.
//
// Serialized shape:
//   link:  [href, label]                       -> <li><a href>label</a></li>
//   group: {"l": label, "i": groupIndex, "c": [children]}
//          -> <li><details><summary>…</summary><sl-sidebar-restore data-index="i"></sl-sidebar-restore><ul>…</ul></details></li>
//
// Group indexes are depth-first ordinals, the same numbering Starlight persists in
// `sessionStorage` (`sl-sidebar-state.open`), so the existing restore/persist scripts keep
// working unchanged. Group open state is page-dependent (the group holding the current
// page starts open), so it is applied by the client script after the tree is built.

const COLLECTED = Symbol.for("hyleon.sidebar-tree");

/**
 * Serialize the sidebar tree once per locale per build process and remember it for the
 * integration that writes `sidebar-tree.json` in `astro:build:done`.
 * @param {import("@astrojs/starlight/utils/routing/types").SidebarEntry[]} sidebar
 * @param {string | undefined} locale Starlight route locale (`undefined` for the root locale)
 */
export function collectSidebarTree(sidebar, locale) {
  const store = globalThis;
  if (!store[COLLECTED]) store[COLLECTED] = {};
  const key = locale || "root";
  if (store[COLLECTED][key]) return store[COLLECTED][key];
  let next = 0;
  /** @param {any[]} entries */
  const walk = (entries) =>
    entries.map((entry) => {
      if (entry.type === "link") {
        const out = [entry.href, entry.label];
        if (entry.badge) out.push({ b: [entry.badge.variant, entry.badge.text] });
        return out;
      }
      const node = { l: entry.label, i: next++, c: walk(entry.entries) };
      if (entry.badge) node.b = [entry.badge.variant, entry.badge.text];
      return node;
    });
  const tree = walk(sidebar);
  store[COLLECTED][key] = tree;
  return tree;
}

/** The collected trees by locale (or null when no page with a sidebar has rendered yet). */
export function collectedSidebarTrees() {
  return globalThis[COLLECTED] || null;
}

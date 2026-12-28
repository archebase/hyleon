import { defineCollection } from "astro:content";
import { z } from "astro/zod";
import { docsLoader, i18nLoader } from "@astrojs/starlight/loaders";
import { docsSchema, i18nSchema } from "@astrojs/starlight/schema";

export const collections = {
  docs: defineCollection({
    loader: docsLoader(),
    schema: docsSchema({
      extend: z.object({
        // Internal maintenance metadata (source of truth for generators).
        // Never rendered into the site: public pages present Hyleon behaviour only.
        reference: z
          .object({
            origin: z.enum(["hyleon", "hyleon-override", "duckdb", "postgres-compat", "unsupported"]).optional(),
            support: z.enum(["full", "partial", "extension", "unsupported"]).optional(),
            chapter: z.string().optional(),
            duckdb_tier: z.string().optional(),
          })
          .optional(),
      }),
    }),
  }),
  // UI strings; Starlight warns when the collection is missing. zh-CN falls back to
  // Starlight built-in translations, en is the built-in default.
  i18n: defineCollection({ loader: i18nLoader(), schema: i18nSchema() }),
};
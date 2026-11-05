export interface FxEntry {
   name: string;
   github_url: string;
}

export interface EffectGroup {
   id: string;
   url: string;
   effects: FxEntry[];
}

export function effectKey(entry: FxEntry): string { return `${entry.github_url}:${entry.name}`; }

export function uniqueEffects(entries: FxEntry[]): FxEntry[] {
   return [...new Map(entries.map((entry) => [effectKey(entry), entry])).values()];
}

export function groupEffects(entries: FxEntry[]): EffectGroup[] {
   const groups = new Map<string, EffectGroup>();
   for (const entry of uniqueEffects(entries)) {
      const id = new URL(entry.github_url).pathname.split("/").slice(1, 3).join("/");
      const group = groups.get(id) ?? { id, url: `https://github.com/${id}`, effects: [] };
      group.effects.push(entry);
      groups.set(id, group);
   }
   return [...groups.values()].sort((a, b) => a.id.localeCompare(b.id));
}

export function selectEffects(selected: Set<string>, entries: FxEntry[], checked: boolean): Set<string> {
   const next = new Set(selected);
   for (const entry of entries) {
      if (checked) next.add(effectKey(entry));
      else next.delete(effectKey(entry));
   }
   return next;
}

export function selectionState(selected: Set<string>, entries: FxEntry[]): "all" | "some" | "none" {
   const count = entries.filter((entry) => selected.has(effectKey(entry))).length;
   if (count === 0) return "none";
   return count === entries.length ? "all" : "some";
}

export function effectPath(entry: FxEntry): string {
   const parts = new URL(entry.github_url).pathname.split("/").slice(1).map(decodeURIComponent);
   return ["Community", ...parts.slice(0, 2), parts[3], ...parts.slice(4)].join("/");
}

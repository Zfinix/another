import { Icon } from "@/components/Icon";

/** The one check mark for anything chosen, finished or saved. */
export function Check({ size, label }: { size?: "sm" | "md" | "lg"; label?: string }) {
  return <Icon name="done" size={size} label={label} style={{ color: "var(--live)" }} />;
}

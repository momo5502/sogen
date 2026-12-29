import { cn } from "@/lib/utils";

export function Panel(props: {
  children: React.ReactNode;
  className?: string;
}) {
  return (
    <div
      className={cn(
        "relative overflow-hidden rounded-2xl border border-white/10 bg-linear-to-b from-[#2c2a28] to-[#222120] shadow-[inset_0_1px_0_rgb(255_255_255/0.05),0_20px_40px_-24px_rgb(0_0_0/0.6)]",
        props.className,
      )}
    >
      {props.children}
    </div>
  );
}

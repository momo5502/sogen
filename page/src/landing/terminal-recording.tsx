import { useEffect, useRef, useState } from "react";
import { cn } from "@/lib/utils";
import "asciinema-player/dist/bundle/asciinema-player.css";
import "./terminal-recording.css";

export interface TerminalRecordingProps {
  source: string;
  title: string;
  posterTime: number;
  speed: number;
}

export function TerminalRecording(props: TerminalRecordingProps) {
  const { source, title, posterTime, speed } = props;
  const container = useRef<HTMLDivElement>(null);
  const [isLoaded, setIsLoaded] = useState(false);

  useEffect(() => {
    const element = container.current;
    if (!element) {
      return;
    }

    let disposed = false;
    let disposePlayer: (() => void) | undefined;

    const createPlayer = async () => {
      const { create } = await import("asciinema-player");
      if (disposed) {
        return;
      }

      const player = create(source, element, {
        poster: `npt:${posterTime}`,
        preload: true,
        cols: 76,
        rows: 16,
        idleTimeLimit: 1,
        speed,
        theme: "sogen",
        fit: "width",
        controls: true,
        cursorMode: "hidden",
      });
      disposePlayer = () => player.dispose();
      setIsLoaded(true);
    };

    const observer = new IntersectionObserver(
      (entries) => {
        if (entries.some((entry) => entry.isIntersecting)) {
          observer.disconnect();
          void createPlayer();
        }
      },
      { rootMargin: "400px" },
    );
    observer.observe(element);

    return () => {
      disposed = true;
      observer.disconnect();
      disposePlayer?.();
    };
  }, [source, posterTime, speed]);

  return (
    <div
      ref={container}
      role="group"
      aria-label={title}
      className={cn(
        "overflow-hidden rounded-xl border border-white/10 bg-[#0c0c0c] shadow-media",
        !isLoaded && "aspect-[5/3] sm:aspect-[9/5]",
      )}
    />
  );
}

import { AppWindow, FileInput, Globe, Repeat, Save, Split } from "lucide-react";
import { Link } from "react-router-dom";
import { Button } from "@/components/ui/button";
import { YoutubeVideo } from "@/components/youtube-video";

import { Header } from "./Header";
import { Architecture } from "./landing/architecture";
import { TerminalRecording } from "./landing/terminal-recording";
import wannacryRecording from "./landing/wannacry.cast?url";
import { Panel } from "./landing/panel";
import { PythonSample } from "./landing/python-sample";

const links = {
  source: "https://github.com/momo5502/sogen",
  discord: "https://discord.sogen.dev",
  wiki: "https://github.com/momo5502/sogen/wiki",
  pythonDocs:
    "https://github.com/momo5502/sogen/blob/main/docs/python/README.md",
  contributors: "https://github.com/momo5502/sogen/graphs/contributors?all=1",
  playStore: "https://play.google.com/store/apps/details?id=dev.sogen.app",
  hexRays: "https://docs.hex-rays.com/add-ons/malware/concepts/emulators/sogen",
};

const features = [
  {
    name: "Hooks",
    icon: Split,
    color: "#f4c04a",
    description:
      "Intercept and instrument instructions, memory accesses, syscalls and API calls.",
  },
  {
    name: "Snapshots",
    icon: Save,
    color: "#cdd24a",
    description: "Save the state of a running program and restore it later.",
  },
  {
    name: "Minidumps",
    icon: FileInput,
    color: "#9fd24a",
    description: "Load the minidump of a Windows process into Sogen.",
  },
  {
    name: "Reproducible runs",
    icon: Repeat,
    color: "#5ecb9a",
    description:
      "Replace clocks and other sources of randomness, so that a program behaves the same every time.",
  },
  {
    name: "Windows, Linux and macOS programs",
    icon: AppWindow,
    color: "#45c2cf",
    description:
      "Windows is supported best. Linux works too, and macOS support is at an early stage.",
  },
  {
    name: "Many host platforms",
    icon: Globe,
    color: "#5cb8f7",
    description:
      "Sogen itself runs on Windows, Linux, macOS, Android, iOS and in the browser.",
  },
];

function TextLink(props: { href: string; children: React.ReactNode }) {
  return (
    <a
      href={props.href}
      target="_blank"
      className="text-white underline decoration-white/30 underline-offset-4 transition-colors hover:decoration-white"
    >
      {props.children}
    </a>
  );
}

function LinkButton(props: {
  href: string;
  primary?: boolean;
  children: React.ReactNode;
}) {
  const isInternal = props.href.startsWith("/");

  return (
    <Button
      asChild
      size="lg"
      variant={props.primary ? "default" : "outline"}
      className={
        props.primary
          ? "h-12 bg-stone-100 px-4 min-[390px]:px-6 text-base font-medium text-stone-950 hover:bg-white"
          : "h-12 border-white/15 bg-transparent px-4 min-[390px]:px-6 text-base font-medium hover:bg-white/5"
      }
    >
      {isInternal ? (
        <Link to={props.href}>{props.children}</Link>
      ) : (
        <a href={props.href} target="_blank">
          {props.children}
        </a>
      )}
    </Button>
  );
}

function Section(props: { children: React.ReactNode }) {
  return (
    <section className="mx-auto w-full max-w-6xl px-4 py-12 sm:px-6 md:py-16">
      {props.children}
    </section>
  );
}

function SectionTitle(props: { children: React.ReactNode }) {
  return (
    <h2 className="text-3xl font-semibold tracking-[-0.025em] text-balance text-stone-50 md:text-4xl md:leading-[1.15]">
      {props.children}
    </h2>
  );
}

function SectionText(props: { title: string; children: React.ReactNode }) {
  return (
    <div className="max-w-2xl">
      <SectionTitle>{props.title}</SectionTitle>
      <div className="mt-5 space-y-4 text-lg leading-relaxed text-stone-300">
        {props.children}
      </div>
    </div>
  );
}

function PanelStack(props: { children: React.ReactNode }) {
  return (
    <section className="mx-auto grid w-full max-w-6xl gap-8 px-4 py-8 sm:px-6 md:gap-12 md:py-12">
      {props.children}
    </section>
  );
}

function MediaPanel(props: {
  title: string;
  media: React.ReactNode;
  children: React.ReactNode;
}) {
  return (
    <Panel className="p-5 min-[390px]:p-7 md:p-10">
      <div className="mx-auto grid max-w-2xl items-center gap-x-12 gap-y-8 lg:max-w-none lg:grid-cols-[2fr_3fr]">
        <SectionText title={props.title}>{props.children}</SectionText>
        <div className="w-full min-w-0">{props.media}</div>
      </div>
    </Panel>
  );
}

function Navigation() {
  return (
    <nav className="mx-auto flex max-w-6xl items-center justify-between gap-2 px-4 py-5 min-[360px]:px-6">
      <div className="flex items-center gap-3 text-lg font-semibold text-stone-50">
        <img src="./sogen.svg" alt="" className="h-8 w-8" />
        Sogen
      </div>
      <div className="flex gap-3 text-[15px] text-stone-400 min-[360px]:gap-5 sm:gap-8">
        <a href={links.wiki} target="_blank" className="hover:text-white">
          Wiki
        </a>
        <a href={links.discord} target="_blank" className="hover:text-white">
          Discord
        </a>
        <a href={links.source} target="_blank" className="hover:text-white">
          GitHub
        </a>
      </div>
    </nav>
  );
}

function Intro() {
  return (
    <section className="px-4 pt-16 pb-12 text-center sm:px-6 md:pt-28 md:pb-16">
      <div className="relative mx-auto max-w-4xl">
        <div className="absolute inset-x-0 -inset-y-6 rounded-full bg-linear-to-r from-yellow-500/15 via-lime-500/10 to-cyan-500/15 blur-3xl" />
        <h1 className="relative [text-shadow:0_2px_16px_rgb(0_0_0/0.5)] mx-auto max-w-4xl text-4xl font-semibold tracking-[-0.035em] text-balance text-white sm:text-5xl md:text-7xl md:leading-[1.05]">
          See everything a program does.
        </h1>
        <p className="relative [text-shadow:0_1px_8px_rgb(0_0_0/0.6)] mx-auto mt-7 max-w-2xl text-lg leading-relaxed text-balance text-stone-300 md:text-xl">
          Sogen is a user-space emulator. You can use it to trace, hook and
          debug programs without running them directly on your system.
        </p>
        <div className="relative mt-10 flex flex-wrap justify-center gap-3">
          <LinkButton href="/playground" primary>
            Try it online
          </LinkButton>
          <LinkButton href={links.source}>View on GitHub</LinkButton>
        </div>
      </div>
    </section>
  );
}

function MalwareStory() {
  return (
    <MediaPanel
      title="Analyze malware"
      media={
        <TerminalRecording
          source={wannacryRecording}
          title="Recording of Sogen running the WannaCry dropper"
          posterTime={7.33}
          speed={1}
        />
      }
    >
      <p>
        Run a sample in Sogen and you get a log of its API calls, syscalls and
        file accesses.
      </p>
      <p>The recording shows the WannaCry dropper running in Sogen.</p>
      <p>
        Hex-Rays includes Sogen in{" "}
        <TextLink href={links.hexRays}>
          IDA Pro's Malware Analysis add-on
        </TextLink>
        .
      </p>
    </MediaPanel>
  );
}

function ProtectionStory() {
  return (
    <MediaPanel
      title="Reverse engineer copy protection"
      media={
        <div className="aspect-video overflow-hidden rounded-xl shadow-media">
          <YoutubeVideo
            id="RkodCUEmiuA"
            title="Talk: Reverse Engineering Denuvo in Hogwarts Legacy"
            startSeconds={9 * 60 + 22}
          />
        </div>
      }
    >
      <p>
        Sogen logs what a protected game reads from your system, like the CPU
        model or the computer name.
      </p>
      <p>
        This talk shows how it was used to analyze Denuvo in Hogwarts Legacy.
      </p>
    </MediaPanel>
  );
}

function DebuggingStory() {
  return (
    <MediaPanel
      title="Debug without being detected"
      media={
        <a
          href="https://momo5502.com/sogen/debugger.png"
          target="_blank"
          aria-label="Open the screenshot in full size"
          className="block overflow-hidden rounded-xl border border-white/10 shadow-media"
        >
          <img
            src="https://momo5502.com/sogen/debugger.png"
            alt="IDA Pro debugging a process that runs in Sogen"
            width={1464}
            height={902}
            className="w-full"
          />
        </a>
      }
    >
      <p>
        Sogen's debugger is part of the emulator and doesn't attach to the
        program, so anti-debugging checks don't detect it.
      </p>
      <p>
        You can connect with IDA Pro, GDB or another client that supports the
        GDB protocol.
      </p>
    </MediaPanel>
  );
}

function GamesStory() {
  return (
    <MediaPanel
      title="Run games"
      media={
        <div className="relative sm:pb-10">
          <img
            src="https://momo5502.com/sogen/game.png"
            alt="A game running in Sogen on a PC"
            width={1283}
            height={754}
            className="w-full rounded-xl shadow-media sm:w-[86%]"
          />
          <div className="mt-6 rounded-[1.5rem] border border-white/20 bg-black p-1.5 shadow-[0_20px_40px_-10px_rgb(0_0_0/0.8)] sm:absolute sm:right-0 sm:bottom-0 sm:mt-0 sm:w-[46%]">
            <img
              src="https://momo5502.com/sogen/android.webp"
              alt="A Windows game running in the Sogen app on an Android phone"
              width={2400}
              height={1080}
              className="w-full rounded-[1.15rem]"
            />
          </div>
        </div>
      }
    >
      <p>
        Sogen can use Hyper-V or KVM to run a game's code directly on your CPU,
        and GPU paravirtualization to render its graphics on your GPU.
      </p>
      <p>
        On Android, you can install the{" "}
        <TextLink href={links.playStore}>Sogen app from Google Play</TextLink>{" "}
        to run Windows games on your phone.
      </p>
    </MediaPanel>
  );
}

function Stories() {
  return (
    <PanelStack>
      <MalwareStory />
      <ProtectionStory />
      <DebuggingStory />
      <GamesStory />
    </PanelStack>
  );
}

function HowItWorks() {
  return (
    <Section>
      <SectionText title="How Sogen works">
        <p>
          Sogen consists of a frontend, a core and a backend. The backend
          determines how fast a program runs and how closely you can analyze it.
        </p>
      </SectionText>
      <div className="mt-14">
        <Architecture />
      </div>
      <div className="mt-16 md:mt-20">
        <Features />
      </div>
    </Section>
  );
}

function Features() {
  return (
    <>
      <SectionTitle>Features</SectionTitle>
      <dl className="mt-10 grid gap-4 sm:grid-cols-2 sm:gap-6 lg:grid-cols-3">
        {features.map((feature) => (
          <Panel key={feature.name} className="p-5 sm:p-6">
            <dt className="flex items-center gap-4 text-lg font-medium text-stone-50 sm:block">
              <div className="flex size-11 flex-none items-center sm:mb-5 justify-center rounded-lg border border-white/10 bg-black/20">
                <feature.icon
                  aria-hidden
                  className="size-5"
                  color={feature.color}
                />
              </div>
              {feature.name}
            </dt>
            <dd className="mt-3 leading-relaxed text-stone-300 sm:mt-2">
              {feature.description}
            </dd>
          </Panel>
        ))}
      </dl>
    </>
  );
}

function TryIt() {
  return (
    <PanelStack>
      <MediaPanel
        title="Run it in your browser"
        media={
          <img
            src="https://momo5502.com/sogen/browser.png"
            alt="Sogen running in a web browser"
            width={1017}
            height={583}
            className="w-full rounded-xl border border-white/10 shadow-media"
          />
        }
      >
        <p>
          Sogen also works as a web app. You can select a program on your
          computer and run it in your browser.
        </p>
        <div className="pt-4">
          <LinkButton href="/playground" primary>
            Open the playground
          </LinkButton>
        </div>
      </MediaPanel>
      <MediaPanel
        title="Use it from Python"
        media={
          <div className="overflow-hidden rounded-xl border border-white/10 bg-[#191817] shadow-media">
            <PythonSample />
          </div>
        }
      >
        <p>
          Install the bindings with{" "}
          <code className="rounded bg-white/10 px-2 py-1 text-base whitespace-nowrap text-white">
            pip install sogen
          </code>
          . The script shown here prints every call to Sleep.
        </p>
        <div className="pt-4">
          <LinkButton href={links.pythonDocs}>Read the Python docs</LinkButton>
        </div>
      </MediaPanel>
    </PanelStack>
  );
}

function Contribute() {
  return (
    <section className="mx-auto max-w-3xl px-6 pt-12 pb-20 text-center md:pt-16 md:pb-24">
      <SectionTitle>Contribute</SectionTitle>
      <p className="mt-6 text-lg leading-relaxed text-balance text-stone-300">
        Many programs don't work yet, usually because they need a syscall that
        isn't implemented. Pull requests are welcome, and you can ask for help
        on Discord.
      </p>
      <div className="mt-10 flex flex-wrap justify-center gap-3">
        <LinkButton href={links.source} primary>
          Open GitHub
        </LinkButton>
        <LinkButton href={links.discord}>Join the Discord</LinkButton>
      </div>
    </section>
  );
}

function Footer() {
  return (
    <footer className="border-t border-white/10">
      <p className="mx-auto max-w-6xl px-6 py-10 text-stone-400">
        Built by <TextLink href="https://momo5502.com">momo5502</TextLink> with
        lots of help from{" "}
        <TextLink href={links.contributors}>the community</TextLink>.
      </p>
    </footer>
  );
}

export function LandingPage() {
  return (
    <>
      <Header
        title="Sogen - User-Space Emulator"
        description="Sogen is a user-space emulator for Windows, Linux and macOS programs. You can use it to trace, hook and debug programs."
      />
      <div className="min-h-screen overflow-x-clip bg-[#191817] bg-linear-to-b from-[#24221f] to-[#191817] to-[60rem] antialiased">
        <Navigation />
        <main>
          <Intro />
          <Stories />
          <HowItWorks />
          <TryIt />
          <Contribute />
        </main>
        <Footer />
      </div>
    </>
  );
}

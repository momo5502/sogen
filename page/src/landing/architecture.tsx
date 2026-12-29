import { Panel } from "./panel";

interface BackendGroup {
  name: string;
  backends: { name: string; platforms: string; url: string }[];
  description: string;
  goodFor: string;
}

const groups: BackendGroup[] = [
  {
    name: "CPU emulation",
    backends: [
      {
        name: "Unicorn",
        platforms: "All platforms",
        url: "https://github.com/unicorn-engine/unicorn",
      },
      {
        name: "icicle",
        platforms: "All platforms",
        url: "https://github.com/icicle-emu/icicle-emu",
      },
    ],
    description:
      "The CPU is emulated in software. You can hook every instruction and memory access, but programs run slowly.",
    goodFor: "Malware analysis and reverse engineering",
  },
  {
    name: "Hypervisor",
    backends: [
      {
        name: "Hyper-V",
        platforms: "Windows",
        url: "https://learn.microsoft.com/en-us/virtualization/api/hypervisor-platform/hypervisor-platform",
      },
      {
        name: "KVM",
        platforms: "Linux",
        url: "https://github.com/momo5502/sogen/blob/main/docs/kvm-backend.md",
      },
      {
        name: "Hypervisor.framework",
        platforms: "macOS",
        url: "https://github.com/momo5502/sogen/blob/main/docs/hvf-backend.md",
      },
    ],
    description:
      "The program runs on your CPU, inside a virtual machine. It's fast and isolated, but you can only hook certain events, such as syscalls.",
    goodFor: "Games and programs you don't trust",
  },
  {
    name: "In-process",
    backends: [
      {
        name: "Umi",
        platforms: "Windows, Linux",
        url: "https://github.com/momo5502/umi",
      },
      {
        name: "FEX",
        platforms: "macOS, Android",
        url: "https://github.com/FEX-Emu/FEX",
      },
      {
        name: "seccomp",
        platforms: "Linux, Android",
        url: "https://github.com/momo5502/sogen/blob/main/docs/seccomp-backend.md",
      },
    ],
    description:
      "The program runs inside Sogen's own process. It's fast and doesn't need a hypervisor, but the program isn't isolated from Sogen.",
    goodFor: "Games on Android and programs you trust",
  },
];

const frontends = [
  { name: "Analyzer", description: "Logs what a program does" },
  { name: "Sandbox", description: "Runs programs isolated from your system" },
  { name: "Python bindings", description: "Control Sogen from a script" },
  { name: "Web app", description: "Runs in the browser" },
  { name: "Android app", description: "Runs games on your phone" },
];

const coreParts = [
  "Syscalls",
  "Memory",
  "Threads",
  "File system",
  "Registry",
  "Network",
  "Windows and input",
  "Graphics",
];

function Layer(props: {
  name: string;
  description: string;
  children: React.ReactNode;
}) {
  return (
    <Panel>
      <div className="px-6 py-5 md:px-8 md:py-6">
        <h3 className="text-2xl font-semibold tracking-tight text-stone-50">
          {props.name}
        </h3>
        <p className="mt-1 text-stone-300">{props.description}</p>
      </div>
      <div className="border-t border-white/10 bg-black/15">
        {props.children}
      </div>
    </Panel>
  );
}

function Connection(props: { children: React.ReactNode }) {
  return (
    <div className="flex h-16 items-center md:h-20 gap-4 pl-6 text-stone-300 md:pl-8">
      <svg
        viewBox="0 0 12 56"
        className="h-11 w-3 flex-none md:h-14 text-stone-300"
        aria-hidden="true"
      >
        <path
          d="M6 1v54M1.5 5.5L6 1l4.5 4.5M1.5 50.5L6 55l4.5-4.5"
          fill="none"
          stroke="currentColor"
          strokeWidth="1.5"
        />
      </svg>
      {props.children}
    </div>
  );
}

function BackendGroupColumn({ group }: { group: BackendGroup }) {
  return (
    <div className="grid gap-y-4 p-6 md:row-span-4 md:grid-rows-subgrid md:gap-y-6 md:px-4 lg:px-8">
      <h4 className="text-stone-400">{group.name}</h4>
      <ul className="space-y-2.5">
        {group.backends.map((backend) => (
          <li
            key={backend.name}
            className="flex flex-wrap items-baseline justify-between gap-x-3 md:block lg:flex"
          >
            <a
              href={backend.url}
              target="_blank"
              className="text-lg font-medium text-stone-50 underline decoration-white/25 underline-offset-4 transition-colors hover:decoration-white"
            >
              {backend.name}
            </a>
            <span className="text-sm text-stone-400 md:block">
              {backend.platforms}
            </span>
          </li>
        ))}
      </ul>
      <p className="leading-relaxed text-stone-300">{group.description}</p>
      <p className="text-stone-200">
        <span className="block text-sm text-stone-400">Good for</span>
        {group.goodFor}
      </p>
    </div>
  );
}

export function Architecture() {
  return (
    <div>
      <Layer name="Frontend" description="The part you use to start a program.">
        <ul className="grid grid-cols-2 gap-x-6 gap-y-4 px-6 py-5 md:gap-x-8 md:px-8 md:py-6 lg:grid-cols-5">
          {frontends.map((frontend) => (
            <li key={frontend.name}>
              <span className="block font-medium text-stone-50">
                {frontend.name}
              </span>
              <span className="mt-0.5 block text-[15px] text-stone-300">
                {frontend.description}
              </span>
            </li>
          ))}
        </ul>
      </Layer>
      <Connection>
        The frontend configures the core and receives events from it
      </Connection>
      <Layer
        name="Core"
        description="Loads the program and does the work of the operating system's kernel."
      >
        <ul className="grid grid-cols-2 gap-x-6 gap-y-2.5 px-6 py-5 font-medium md:gap-x-8 md:px-8 md:py-6 text-stone-50 sm:grid-cols-4">
          {coreParts.map((part) => (
            <li key={part}>{part}</li>
          ))}
        </ul>
      </Layer>
      <Connection>
        The backend stops at every syscall and lets the core handle it
      </Connection>
      <Layer
        name="Backend"
        description="Executes the program's code. You can choose between several backends."
      >
        <div className="grid divide-y divide-white/10 md:grid-cols-3 md:divide-x md:divide-y-0">
          {groups.map((group) => (
            <BackendGroupColumn key={group.name} group={group} />
          ))}
        </div>
      </Layer>
    </div>
  );
}

import { Highlight } from "prism-react-renderer";
import type { PrismTheme } from "prism-react-renderer";

const code = `import ctypes
import sogen

app = sogen.windows.create_application(
    "c:/test-sample.exe",
    emulation_root="./root")

@sogen.windows.api_call(
    cc=sogen.CallingConvention.stdcall,
    params=[ctypes.c_uint32])
def on_sleep(call, params):
    print(f"Sleep({params[0]})")

app.hooks.apis["Sleep"] = on_sleep
app.start()`;

const theme: PrismTheme = {
  plain: {
    color: "#e6e6e6",
    backgroundColor: "transparent",
  },
  styles: [
    {
      types: ["comment"],
      style: { color: "#8a8a8a", fontStyle: "italic" },
    },
    {
      types: ["keyword", "builtin", "decorator", "important", "atrule"],
      style: { color: "#F3A71F" },
    },
    {
      types: ["function", "property", "namespace", "symbol"],
      style: { color: "#2AA8F5" },
    },
    {
      types: ["string"],
      style: { color: "#9ABB28" },
    },
    {
      types: ["number", "boolean"],
      style: { color: "#E25A48" },
    },
    {
      types: ["operator", "punctuation"],
      style: { color: "#9a9a9a" },
    },
    {
      types: ["class-name", "constant"],
      style: { color: "#2AA8F5" },
    },
  ],
};

export function PythonSample() {
  return (
    <Highlight theme={theme} code={code} language="python">
      {({ tokens, getLineProps, getTokenProps }) => (
        <pre className="overflow-x-auto px-3 py-5 font-mono text-xs sm:px-5 sm:text-[13px] leading-[19px]">
          {tokens.map((line, i) => (
            <div key={i} {...getLineProps({ line })}>
              {line.map((token, key) => (
                <span key={key} {...getTokenProps({ token })} />
              ))}
            </div>
          ))}
        </pre>
      )}
    </Highlight>
  );
}

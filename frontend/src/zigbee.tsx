import type { JSX } from "@solidjs/web";
import { type Component, createSignal, For, onCleanup, onSettled, Show } from "solid-js";

import { Layout } from "./components/layout/layout";
import { useStore } from "./contexts/store";
import { useToast } from "./contexts/toast";

const API_URL = import.meta.env.PROD
  ? `http://${window.location.host}/`
  : import.meta.env.VITE_BASE_URL;

const POLL_MS = 1500;
const MODE_TEMPERATURE = 2;

interface HubColor {
  // 0: hue and saturation, 1: CIE x and y, 2: color temperature in mireds
  mode: number;
  a: number;
  b: number;
  plugin: number;
  rgb: [number, number, number];
}

interface Signal {
  signalKhz: number;
  signalStrength: number;
  signalTogether: boolean;
}

interface ZigbeeState extends Signal {
  joined: boolean;
  running: boolean;
  paused: boolean;
  crash: string;
  current: number;
  colors: HubColor[];
}

const SPEEDS = [
  { value: 2000, label: "2 MHz (safest)" },
  { value: 4000, label: "4 MHz" },
  { value: 5000, label: "5 MHz" },
  { value: 8000, label: "8 MHz" },
  { value: 10000, label: "10 MHz (fastest)" },
];

const STRENGTHS = ["Weak", "Medium", "Normal", "Strong"];

const HUES = [
  { until: 15, name: "Red" },
  { until: 45, name: "Orange" },
  { until: 70, name: "Yellow" },
  { until: 165, name: "Green" },
  { until: 200, name: "Turquoise" },
  { until: 255, name: "Blue" },
  { until: 290, name: "Purple" },
  { until: 345, name: "Pink" },
  { until: 360, name: "Red" },
];

const colorKey = (color: HubColor) => `${color.mode}-${color.a}-${color.b}`;

const colorName = ({ mode, a, rgb: [r, g, b] }: HubColor) => {
  if (mode === MODE_TEMPERATURE) return `White, ${Math.round(1e4 / Math.max(a, 1)) * 100} K`;
  const max = Math.max(r, g, b);
  const range = max - Math.min(r, g, b);
  if (range < max * 0.2) return "White";
  const sector =
    max === r ? (g - b) / range : max === g ? (b - r) / range + 2 : (r - g) / range + 4;
  const hue = (sector * 60 + 360) % 360;
  const name = HUES.find(({ until }) => hue < until)?.name ?? "Red";
  return range < max * 0.55 ? `Light ${name.toLowerCase()}` : name;
};

// presets of a hub can look the same, the received values tell them apart
const colorValues = ({ mode, a, b }: HubColor) =>
  mode === MODE_TEMPERATURE ? `${a} mireds` : mode ? `x ${a}, y ${b}` : `hue ${a}, sat ${b}`;

const Row: Component<{ label: string; for: string; children: JSX.Element }> = (props) => (
  <div class="space-y-1.5">
    <label class="block text-sm font-medium" for={props.for}>
      {props.label}
    </label>
    {props.children}
  </div>
);

const Zigbee: Component = () => {
  const [store] = useStore();
  const { toast } = useToast();

  const [state, setState] = createSignal<ZigbeeState | null>(null);
  const [failed, setFailed] = createSignal(false);
  // a poll that was sent before a change would bring the old value back
  let changes = 0;
  let timer: ReturnType<typeof setTimeout> | undefined;
  let closed = false;

  // the next request waits for the answer, the device is slow with parallel ones
  const poll = async () => {
    const before = changes;
    try {
      const response = await fetch(`${API_URL}api/zigbee`);
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const data: ZigbeeState = await response.json();
      if (before === changes) setState(data);
      setFailed(false);
    } catch {
      setFailed(true);
    }
    if (!closed) timer = setTimeout(poll, POLL_MS);
  };

  onSettled(() => {
    void poll();
  });
  onCleanup(() => {
    closed = true;
    clearTimeout(timer);
  });

  const request = async (method: string, path: string) => {
    changes++;
    try {
      return (await fetch(`${API_URL}api/zigbee${path}`, { method })).ok;
    } catch {
      return false;
    } finally {
      changes++;
    }
  };

  const assign = async (color: HubColor, select: HTMLSelectElement) => {
    const plugin = parseInt(select.value, 10);
    const { mode, a, b } = color;
    if (await request("PATCH", `?mode=${mode}&a=${a}&b=${b}&plugin=${plugin}`)) {
      const key = colorKey(color);
      setState(
        (s) =>
          s && {
            ...s,
            colors: s.colors.map((c) => (colorKey(c) === key ? { ...c, plugin } : c)),
          },
      );
      toast("Color saved", 1500);
    } else {
      select.value = String(color.plugin);
      toast("Failed to save color", 2000);
    }
  };

  const changeSignal = async (
    change: Partial<Signal>,
    element: HTMLInputElement | HTMLSelectElement,
  ) => {
    const current = state();
    if (!current) return;
    const next = { ...current, ...change };
    const query = `khz=${next.signalKhz}&strength=${next.signalStrength}&together=${Number(next.signalTogether)}`;
    if (await request("PATCH", `/signal?${query}`)) {
      setState((s) => s && { ...s, ...change });
      toast("Panel signal saved", 1500);
    } else {
      if (element instanceof HTMLInputElement) {
        element.checked = current.signalTogether;
      } else {
        element.value = String("signalKhz" in change ? current.signalKhz : current.signalStrength);
      }
      toast("Failed to save panel signal", 2000);
    }
  };

  const search = async () => {
    if (
      window.confirm(
        "The lamp restarts and looks for a hub for two minutes. Add it in the app of your hub during that time.",
      ) &&
      !(await request("POST", "/search"))
    ) {
      toast("Failed to start the search", 2000);
    }
  };

  const reset = async () => {
    if (
      window.confirm(
        'Forget Wi-Fi and hub? The lamp restarts and opens the "IKEA" Wi-Fi network, where you set it up again. Your color assignments are kept.',
      ) &&
      !(await request("POST", "/reset"))
    ) {
      toast("Failed to reset the lamp", 2000);
    }
  };

  const status = () => {
    const s = state();
    if (failed()) return { text: "The lamp does not answer", dot: "bg-danger" };
    if (!s) return { text: "Loading…", dot: "bg-muted" };
    if (s.joined) return { text: "Connected to your hub", dot: "bg-emerald-400" };
    if (s.paused) return { text: "Off after several crashes", dot: "bg-danger" };
    if (s.running) return { text: "The hub does not answer", dot: "bg-amber-400" };
    return { text: "Not connected to a hub", dot: "bg-amber-400" };
  };

  const currentKey = () => {
    const color = state()?.colors[state()?.current ?? -1];
    return color && colorKey(color);
  };
  // the newest one is on top
  const colors = () => [...(state()?.colors ?? [])].reverse();

  return (
    <Layout
      content={
        <div class="mx-auto w-full max-w-3xl space-y-5 p-4 lg:p-8">
          <div class="flex flex-wrap items-end justify-between gap-3">
            <div>
              <h1 class="text-2xl font-semibold tracking-tight">Hub Colors</h1>
              <p class="mt-1 text-sm text-muted">
                Pick a color for the lamp in the app of your hub. It appears here, then choose what
                the lamp shows for it.
              </p>
            </div>
            <span class="inline-flex items-center gap-2 rounded-full border border-line bg-surface px-3 py-1 text-xs font-medium">
              <span class={`size-1.5 rounded-full ${status().dot}`} />
              {status().text}
            </span>
          </div>

          <Show when={state() && store.plugins.length > 0}>
            <Show
              when={colors().length > 0}
              fallback={
                <div class="card px-6 py-14 text-center text-sm text-muted">
                  No color received yet.
                </div>
              }
            >
              <ul class="space-y-2">
                <For each={colors()} keyed={colorKey}>
                  {(color) => {
                    const isCurrent = () => currentKey() === colorKey(color());
                    return (
                      <li
                        class={`card flex items-center gap-3 p-3 ${
                          isCurrent() ? "border-accent/60 ring-1 ring-accent/30" : ""
                        }`}
                      >
                        <span
                          class="size-8 shrink-0 rounded-full ring-1 ring-line"
                          style={{ "background-color": `rgb(${color().rgb.join()})` }}
                        />
                        <span class="min-w-0 flex-1">
                          <span class="block text-sm font-medium">
                            {colorName(color())}
                            <Show when={isCurrent()}>
                              <span class="ml-2 text-xs text-muted">now</span>
                            </Show>
                          </span>
                          <span class="block truncate text-xs text-muted">
                            {colorValues(color())}
                          </span>
                        </span>
                        <select
                          aria-label={`Animation for ${colorName(color())}, ${colorValues(color())}`}
                          value={color().plugin}
                          onChange={(e) => void assign(color(), e.currentTarget)}
                          class="input max-w-[50%] sm:max-w-64"
                        >
                          <option value={0}>Nothing</option>
                          <For each={store.plugins}>
                            {(plugin) => <option value={plugin.id}>{plugin.name}</option>}
                          </For>
                        </select>
                      </li>
                    );
                  }}
                </For>
              </ul>
            </Show>
          </Show>

          <Show when={state()}>
            <section class="card space-y-4 p-4 lg:p-5">
              <div>
                <h2 class="flex items-center gap-2 text-sm font-semibold">
                  <i class="fa-solid fa-wave-square w-4 text-center text-accent" />
                  Panel signal
                </h2>
                <p class="mt-1 text-xs text-muted">
                  If single LEDs flicker, use a slower speed. Changes apply at once.
                </p>
              </div>
              <div class="grid grid-cols-1 gap-4 sm:grid-cols-2">
                <Row label="Speed" for="signal-speed">
                  <select
                    id="signal-speed"
                    value={state()?.signalKhz}
                    onChange={(e) =>
                      void changeSignal(
                        { signalKhz: parseInt(e.currentTarget.value, 10) },
                        e.currentTarget,
                      )
                    }
                    class="input"
                  >
                    <For each={SPEEDS}>
                      {(speed) => <option value={speed.value}>{speed.label}</option>}
                    </For>
                  </select>
                </Row>
                <Row label="Pin strength" for="signal-strength">
                  <select
                    id="signal-strength"
                    value={state()?.signalStrength}
                    onChange={(e) =>
                      void changeSignal(
                        { signalStrength: parseInt(e.currentTarget.value, 10) },
                        e.currentTarget,
                      )
                    }
                    class="input"
                  >
                    <For each={STRENGTHS}>
                      {(strength, index) => <option value={index()}>{strength}</option>}
                    </For>
                  </select>
                </Row>
              </div>
              <label
                class="flex cursor-pointer items-center justify-between gap-4"
                for="signal-together"
              >
                <span>
                  <span class="block text-sm font-medium">Dim all LEDs together</span>
                  <span class="block text-xs text-muted">When off, the LEDs take turns.</span>
                </span>
                <input
                  id="signal-together"
                  type="checkbox"
                  checked={state()?.signalTogether}
                  onChange={(e) =>
                    void changeSignal({ signalTogether: e.currentTarget.checked }, e.currentTarget)
                  }
                  class="switch"
                />
              </label>
            </section>
          </Show>

          <Show when={state()?.crash}>
            <p class="text-xs break-words text-muted">Last unplanned restart: {state()?.crash}</p>
          </Show>
        </div>
      }
      sidebar={
        <div class="space-y-3">
          <h3 class="section-title">Hub</h3>
          <Show when={state() && !state()?.joined}>
            <button type="button" onClick={() => void search()} class="btn w-full">
              <i class="fa-solid fa-magnifying-glass" />
              Search for a hub
            </button>
          </Show>
          <button type="button" onClick={() => void reset()} class="btn btn-danger w-full">
            <i class="fa-solid fa-link-slash" />
            Forget Wi-Fi and hub
          </button>
        </div>
      }
    />
  );
};

export default Zigbee;

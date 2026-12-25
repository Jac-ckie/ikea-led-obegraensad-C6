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
  // 0: not in a group, all colors of a group have the same plugin
  group: number;
  rgb: [number, number, number];
}

// a single color, or all colors of a group
interface Entry {
  key: string;
  colors: HubColor[];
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
  // on/off and brightness of the hub control the display
  follow: boolean;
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

const entryName = ({ colors }: Entry) => [...new Set(colors.map(colorName))].join(", ");

const isUnused = (color: HubColor) => color.plugin === 0 && color.group === 0;

const Swatch: Component<{ color: HubColor; class?: string }> = (props) => (
  <span
    class={`block size-8 shrink-0 rounded-full ring-1 ring-line ${props.class ?? ""}`}
    style={{ "background-color": `rgb(${props.color.rgb.join()})` }}
  />
);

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
  const [isEditing, setIsEditing] = createSignal(false);
  const [selected, setSelected] = createSignal<string[]>([]);
  // a poll that was sent before a change would bring the old value back
  let changes = 0;
  let timer: ReturnType<typeof setTimeout> | undefined;
  let closed = false;

  // the next request waits for the answer, the device is slow with parallel ones
  const load = async () => {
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
  };

  const poll = async () => {
    await load();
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
      const isSame = (c: HubColor) =>
        colorKey(c) === colorKey(color) || (color.group > 0 && c.group === color.group);
      setState(
        (s) =>
          s && {
            ...s,
            colors: s.colors.map((c) => (isSame(c) ? { ...c, plugin } : c)),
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

  const changeFollow = async (element: HTMLInputElement) => {
    const follow = element.checked;
    if (await request("PATCH", `/follow?enabled=${Number(follow)}`)) {
      setState((s) => s && { ...s, follow });
      toast(follow ? "Following your hub" : "No longer following your hub", 1500);
    } else {
      element.checked = !follow;
      toast("Failed to save the setting", 2000);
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
  // the newest one is on top, a group is where its newest color is
  const entries = () => {
    const list: Entry[] = [];
    for (const color of [...(state()?.colors ?? [])].reverse()) {
      const key = color.group > 0 ? `group-${color.group}` : colorKey(color);
      const entry = list.find((e) => e.key === key);
      if (entry) entry.colors.push(color);
      else list.push({ key, colors: [color] });
    }
    return list;
  };

  const chosen = () => (state()?.colors ?? []).filter((c) => selected().includes(colorKey(c)));
  const select = (colors: HubColor[], isSelected: boolean) => {
    const keys = colors.map(colorKey);
    setSelected((s) => [...s.filter((key) => !keys.includes(key)), ...(isSelected ? keys : [])]);
  };
  const stopEditing = () => {
    setIsEditing(false);
    setSelected([]);
  };

  const changeColors = async (action: "group" | "ungroup" | "remove", done: string) => {
    const colors = chosen();
    if (
      action === "remove" &&
      colors.some((c) => c.plugin > 0) &&
      !window.confirm("Some of these colors have an animation. Remove them anyway?")
    ) {
      return;
    }
    if (await request("POST", `/${action}?colors=${colors.map(colorKey).join()}`)) {
      setSelected([]);
      toast(done, 1500);
    } else {
      toast("Failed to change the colors", 2000);
    }
    await load();
  };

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

          <Show when={state()}>
            <label
              class="card flex cursor-pointer items-center justify-between gap-4 p-4 lg:p-5"
              for="follow-hub"
            >
              <span>
                <span class="block text-sm font-semibold">Follow on/off and brightness</span>
                <span class="mt-1 block text-xs text-muted">
                  The app of your hub switches and dims the display. When off, only this Web GUI and
                  the button do. Colors work either way.
                </span>
              </span>
              <input
                id="follow-hub"
                type="checkbox"
                checked={state()?.follow}
                onChange={(e) => void changeFollow(e.currentTarget)}
                class="switch shrink-0"
              />
            </label>
          </Show>

          <Show when={state() && store.plugins.length > 0}>
            <Show
              when={entries().length > 0}
              fallback={
                <div class="card px-6 py-14 text-center text-sm text-muted">
                  No color received yet.
                </div>
              }
            >
              <div class="flex flex-wrap justify-end gap-2">
                <Show
                  when={isEditing()}
                  fallback={
                    <button type="button" onClick={() => setIsEditing(true)} class="btn">
                      <i class="fa-solid fa-pen" />
                      Group or remove
                    </button>
                  }
                >
                  <button
                    type="button"
                    onClick={() =>
                      setSelected((state()?.colors ?? []).filter(isUnused).map(colorKey))
                    }
                    disabled={!state()?.colors.some(isUnused)}
                    class="btn"
                  >
                    Select unused
                  </button>
                  <button
                    type="button"
                    onClick={() => void changeColors("group", "Colors grouped")}
                    disabled={chosen().length < 2}
                    class="btn"
                  >
                    <i class="fa-solid fa-object-group" />
                    Group
                  </button>
                  <button
                    type="button"
                    onClick={() => void changeColors("ungroup", "Taken out of the group")}
                    disabled={!chosen().some((c) => c.group > 0)}
                    class="btn"
                  >
                    <i class="fa-solid fa-object-ungroup" />
                    Ungroup
                  </button>
                  <button
                    type="button"
                    onClick={() => void changeColors("remove", "Colors removed")}
                    disabled={chosen().length === 0}
                    class="btn btn-danger"
                  >
                    <i class="fa-solid fa-trash" />
                    Remove
                  </button>
                  <button type="button" onClick={stopEditing} class="btn btn-accent">
                    Done
                  </button>
                </Show>
              </div>
              <Show when={isEditing()}>
                <p class="text-xs text-muted">
                  Grouped colors share one animation. A removed color comes back when you switch to
                  it again in the app of your hub.
                </p>
              </Show>
              <ul class="space-y-2">
                <For each={entries()} keyed={(entry) => entry.key}>
                  {(entry) => {
                    const first = () => entry().colors[0];
                    const isGroup = () => entry().colors.length > 1;
                    const isCurrent = () =>
                      entry().colors.some((color) => colorKey(color) === currentKey());
                    const isSelected = () =>
                      entry().colors.every((color) => selected().includes(colorKey(color)));
                    const details = () =>
                      isGroup() ? `${entry().colors.length} colors` : colorValues(first());
                    return (
                      <li
                        class={`card p-3 ${
                          isCurrent() ? "border-accent/60 ring-1 ring-accent/30" : ""
                        }`}
                      >
                        <div class="flex items-center gap-3">
                          <Show when={isEditing()}>
                            <input
                              type="checkbox"
                              aria-label={`Select ${entryName(entry())}, ${details()}`}
                              checked={isSelected()}
                              onChange={(e) => select(entry().colors, e.currentTarget.checked)}
                              class="size-5 shrink-0 accent-accent"
                            />
                          </Show>
                          <span class="flex shrink-0">
                            <For each={entry().colors.slice(0, 3)} keyed={false}>
                              {(color, index) => (
                                <Swatch color={color()} class={index > 0 ? "-ml-5" : ""} />
                              )}
                            </For>
                          </span>
                          <span class="min-w-0 flex-1">
                            <span class="block text-sm font-medium">
                              {entryName(entry())}
                              <Show when={isCurrent()}>
                                <span class="ml-2 text-xs text-muted">now</span>
                              </Show>
                            </span>
                            <span class="block truncate text-xs text-muted">{details()}</span>
                          </span>
                          <select
                            aria-label={`Animation for ${entryName(entry())}, ${details()}`}
                            value={first().plugin}
                            onChange={(e) => void assign(first(), e.currentTarget)}
                            class="input max-w-[45%] sm:max-w-64"
                          >
                            <option value={0}>Nothing</option>
                            <For each={store.plugins}>
                              {(plugin) => <option value={plugin.id}>{plugin.name}</option>}
                            </For>
                          </select>
                        </div>
                        <Show when={isEditing() && isGroup()}>
                          <ul class="mt-3 space-y-2 border-t border-line pt-3 pl-8">
                            <For each={entry().colors} keyed={colorKey}>
                              {(color) => (
                                <li>
                                  <label class="flex cursor-pointer items-center gap-3 text-xs">
                                    <input
                                      type="checkbox"
                                      checked={selected().includes(colorKey(color()))}
                                      onChange={(e) => select([color()], e.currentTarget.checked)}
                                      class="size-5 shrink-0 accent-accent"
                                    />
                                    <Swatch color={color()} />
                                    <span>
                                      {colorName(color())}
                                      <span class="block text-muted">{colorValues(color())}</span>
                                    </span>
                                  </label>
                                </li>
                              )}
                            </For>
                          </ul>
                        </Show>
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

import { type Component, For, Show } from "solid-js";

import { Layout } from "./components/layout/layout";
import { useStore } from "./contexts/store";
import { useToast } from "./contexts/toast";
import type { ScheduleItem, ScheduleStep, ScheduleTime, Store } from "./types";

const API_URL = import.meta.env.PROD
  ? `http://${window.location.host}/`
  : import.meta.env.VITE_BASE_URL;

export const ResetScheduleButton = () => {
  const { toast } = useToast();

  return (
    <button
      type="button"
      onClick={async () => {
        try {
          const response = await fetch(`${API_URL}api/schedule/clear`);

          if (response.ok) {
            toast("Reset schedule successfully", 2000);
          }
        } catch {
          toast("Failed to reset schedule", 2000);
        }
      }}
      class="btn btn-danger w-full"
    >
      <i class="fa-solid fa-rotate-left" />
      Reset Scheduler
    </button>
  );
};

// plugin id of a set time that starts the rotation
const ROTATION = 0;

const isTime = (item: ScheduleItem): item is ScheduleTime => "time" in item;
const getTimes = (schedule: ScheduleItem[]) => schedule.filter(isTime);
const getSteps = (schedule: ScheduleItem[]) =>
  schedule.filter((item): item is ScheduleStep => !isTime(item));

export const nextTime = (store: Store) => {
  const times = getTimes(store.schedule).map((item) => item.time);
  return times.find((time) => time > (store.scheduleTime ?? "")) ?? times[0];
};

const findProblem = (schedule: ScheduleItem[]) => {
  const times = getTimes(schedule).map((item) => item.time);
  if (schedule.length === 0) return "Cannot start empty schedule";
  if (times.includes("")) return "Enter a time for every row";
  if (new Set(times).size < times.length) return "Every set time must be different";
  if (
    getSteps(schedule).length === 0 &&
    getTimes(schedule).some((item) => item.pluginId === ROTATION)
  ) {
    return "Add plugins to the rotation first";
  }
};

const useScheduleControls = () => {
  const [store] = useStore();
  const { toast } = useToast();

  const request = async (path: string, success: string, failure: string, init?: RequestInit) => {
    try {
      const response = await fetch(`${API_URL}api/schedule${path}`, init);
      toast(response.ok ? success : failure, 2000);
    } catch {
      toast(failure, 2000);
    }
  };

  const toggle = async () => {
    if (store.isActiveScheduler) {
      await request("/stop", "Stopped schedule successfully", "Failed to stop schedule");
      return;
    }

    const problem = findProblem(store.schedule);
    if (problem) {
      toast(problem, 2500);
      return;
    }

    await request("", "Schedule started successfully", "Failed to start schedule", {
      method: "POST",
      body: new URLSearchParams({ schedule: JSON.stringify(store.schedule) }),
    });
  };

  const resume = () => request("/start", "Schedule resumed", "Failed to resume schedule");

  return { toggle, resume };
};

export const ToggleScheduleButton = () => {
  const [store] = useStore();
  const { toggle } = useScheduleControls();

  return (
    <button
      type="button"
      onClick={toggle}
      class={`btn w-full ${store.isActiveScheduler ? "btn-danger" : "btn-accent"}`}
    >
      <i class={`fa-solid ${store.isActiveScheduler ? "fa-stop" : "fa-play"}`} />
      {store.isActiveScheduler ? "Stop Scheduler" : "Start Scheduler"}
    </button>
  );
};

const formatDuration = (seconds: number) =>
  seconds >= 3600
    ? `${Math.floor(seconds / 3600)}h ${Math.round((seconds % 3600) / 60)}m`
    : seconds >= 60
      ? `${Math.floor(seconds / 60)}m ${seconds % 60}s`
      : `${seconds}s`;

// one hour after the last set time, or the next hour that is still free
const suggestTime = (times: string[]) => {
  let hour = times.length > 0 ? parseInt(times[times.length - 1], 10) || 0 : 7;
  let time: string;
  do {
    hour = (hour + 1) % 24;
    time = `${String(hour).padStart(2, "0")}:00`;
  } while (times.includes(time) && times.length < 24);
  return time;
};

const Scheduler: Component = () => {
  const [store, actions] = useStore();
  const { toggle, resume } = useScheduleControls();

  const steps = () => getSteps(store.schedule);
  const times = () => getTimes(store.schedule);
  const setSteps = (next: ScheduleStep[]) => actions.setSchedule([...next, ...times()]);
  const setTimes = (next: ScheduleTime[]) => actions.setSchedule([...steps(), ...next]);
  const replace = <T,>(list: T[], index: number, changes: Partial<T>) =>
    list.map((item, i) => (i === index ? { ...item, ...changes } : item));
  const remove = <T,>(list: T[], index: number) => list.filter((_, i) => i !== index);

  const defaultPluginId = () => store.plugins[0]?.id ?? 1;
  const addStep = () => setSteps([...steps(), { pluginId: defaultPluginId(), duration: 1 }]);
  const addTime = () =>
    setTimes([
      ...times(),
      { pluginId: defaultPluginId(), time: suggestTime(times().map((item) => item.time)) },
    ]);

  const pluginName = (id: number) =>
    id === ROTATION
      ? "Rotation"
      : (store.plugins?.find((p) => p.id === id)?.name ?? "Unknown Plugin");
  const totalSeconds = () => steps().reduce((sum, item) => sum + (item.duration || 0), 0);

  const rotationIsScheduled = () => times().some((item) => item.pluginId === ROTATION);
  const rotationIsRunning = () =>
    store.isActiveScheduler &&
    !store.scheduleHeld &&
    (times().length === 0 ||
      times().find((item) => item.time === store.scheduleTime)?.pluginId === ROTATION);

  const status = () => {
    if (times().length === 0) return "Running";
    if (!store.scheduleTime) return "Waiting for the time";
    return store.scheduleHeld ? `Paused until ${nextTime(store)}` : `Next at ${nextTime(store)}`;
  };

  const rowClass = (current: boolean) =>
    `card flex flex-col gap-3 p-3 transition sm:flex-row sm:items-center ${
      current ? "border-accent/60 ring-1 ring-accent/30" : ""
    }`;

  const RemoveButton = (props: { label: string; onClick: () => void }) => (
    <button
      type="button"
      onClick={() => props.onClick()}
      class="btn btn-ghost btn-danger btn-icon"
      aria-label={props.label}
    >
      <i class="fa-solid fa-trash" />
    </button>
  );

  const PluginSelect = (props: {
    label: string;
    value: number;
    withRotation?: boolean;
    onChange: (pluginId: number) => void;
  }) => (
    <select
      aria-label={props.label}
      value={props.value}
      onChange={(e) => props.onChange(parseInt(e.currentTarget.value, 10))}
      class="input"
    >
      <Show when={props.withRotation}>
        <option value={ROTATION}>↻ Rotation</option>
      </Show>
      <For each={store.plugins}>{(plugin) => <option value={plugin.id}>{plugin.name}</option>}</For>
    </select>
  );

  return (
    <Layout
      content={
        <div class="mx-auto w-full max-w-3xl space-y-7 p-4 lg:p-8">
          <div class="flex flex-wrap items-end justify-between gap-3">
            <div>
              <h1 class="text-2xl font-semibold tracking-tight">Scheduler</h1>
              <p class="mt-1 text-sm text-muted">
                Change plugins at set times, in rotation, or both.
              </p>
            </div>
            <Show when={store.isActiveScheduler}>
              <span class="inline-flex items-center gap-2 rounded-full border border-emerald-400/30 bg-emerald-400/10 px-3 py-1 text-xs font-medium text-success">
                <span class="size-1.5 animate-pulse rounded-full bg-emerald-400" />
                {status()}
              </span>
            </Show>
          </div>

          <section class="space-y-3">
            <div>
              <h2 class="font-semibold">Set times</h2>
              <p class="text-sm text-muted">
                Every day at this time, the plugin starts and stays until the next set time.
              </p>
            </div>
            <Show when={times().length > 0}>
              <ol class="space-y-2">
                <For each={times()} keyed={false}>
                  {(item, index) => (
                    <li
                      class={rowClass(
                        store.isActiveScheduler &&
                          !store.scheduleHeld &&
                          store.scheduleTime === item().time,
                      )}
                    >
                      <Show
                        when={!store.isActiveScheduler}
                        fallback={
                          <div class="flex min-w-0 items-center gap-4 text-sm">
                            <span class="font-semibold tabular-nums">{item().time}</span>
                            <span class="truncate">{pluginName(item().pluginId)}</span>
                          </div>
                        }
                      >
                        <input
                          type="time"
                          aria-label={`Set time ${index + 1}`}
                          value={item().time}
                          onChange={(e) =>
                            setTimes(replace(times(), index, { time: e.currentTarget.value }))
                          }
                          class="input tabular-nums sm:w-36"
                        />
                        <div class="flex min-w-0 flex-1 items-center gap-2">
                          <PluginSelect
                            label={`Plugin for set time ${index + 1}`}
                            value={item().pluginId}
                            withRotation
                            onChange={(pluginId) => setTimes(replace(times(), index, { pluginId }))}
                          />
                          <RemoveButton
                            label={`Remove set time ${index + 1}`}
                            onClick={() => setTimes(remove(times(), index))}
                          />
                        </div>
                      </Show>
                    </li>
                  )}
                </For>
              </ol>
            </Show>
            <Show when={!store.isActiveScheduler}>
              <button type="button" onClick={addTime} class="btn w-full">
                <i class="fa-solid fa-plus" />
                Add set time
              </button>
            </Show>
          </section>

          <section class="space-y-3">
            <div>
              <h2 class="font-semibold">Rotation</h2>
              <p class="text-sm text-muted">
                Cycles through these plugins
                <Show when={steps().length > 0}>
                  {" "}
                  · {steps().length} {steps().length === 1 ? "step" : "steps"} ·{" "}
                  {formatDuration(totalSeconds())} loop
                </Show>
              </p>
              <Show when={steps().length > 0 && times().length > 0 && !rotationIsScheduled()}>
                <p class="mt-2 text-sm text-accent">
                  With set times, the rotation only runs when one of them is set to “Rotation”.
                </p>
              </Show>
            </div>
            <Show when={steps().length > 0}>
              <ol class="space-y-2">
                <For each={steps()} keyed={false}>
                  {(item, index) => {
                    const isCurrent = () => rotationIsRunning() && store.plugin === item().pluginId;
                    return (
                      <li class={rowClass(isCurrent())}>
                        <div class="flex min-w-0 flex-1 items-center gap-3">
                          <span
                            class={`grid size-8 shrink-0 place-items-center rounded-lg text-xs font-semibold tabular-nums ${
                              isCurrent() ? "bg-accent text-accent-fg" : "bg-raised text-muted"
                            }`}
                          >
                            {index + 1}
                          </span>
                          <Show
                            when={!store.isActiveScheduler}
                            fallback={
                              <span class="truncate text-sm font-medium">
                                {pluginName(item().pluginId)}
                              </span>
                            }
                          >
                            <PluginSelect
                              label={`Plugin for step ${index + 1}`}
                              value={item().pluginId}
                              onChange={(pluginId) =>
                                setSteps(replace(steps(), index, { pluginId }))
                              }
                            />
                          </Show>
                        </div>
                        <Show
                          when={!store.isActiveScheduler}
                          fallback={
                            <span class="pl-11 text-sm tabular-nums text-muted sm:pl-0">
                              {formatDuration(item().duration)}
                            </span>
                          }
                        >
                          <div class="flex items-center gap-2 pl-11 sm:pl-0">
                            <div class="relative flex-1 sm:w-36 sm:flex-initial">
                              <input
                                type="number"
                                min="1"
                                max="86400"
                                aria-label={`Duration for step ${index + 1} in seconds`}
                                value={item().duration}
                                onInput={(e) =>
                                  setSteps(
                                    replace(steps(), index, {
                                      duration: parseInt(e.currentTarget.value, 10),
                                    }),
                                  )
                                }
                                class="input pr-12 tabular-nums"
                              />
                              <span class="pointer-events-none absolute top-1/2 right-3 -translate-y-1/2 text-xs text-muted">
                                sec
                              </span>
                            </div>
                            <RemoveButton
                              label={`Remove step ${index + 1}`}
                              onClick={() => setSteps(remove(steps(), index))}
                            />
                          </div>
                        </Show>
                      </li>
                    );
                  }}
                </For>
              </ol>
            </Show>
            <Show when={!store.isActiveScheduler}>
              <button type="button" onClick={addStep} class="btn w-full">
                <i class="fa-solid fa-plus" />
                Add plugin
              </button>
            </Show>
          </section>

          <Show when={store.schedule.length > 0}>
            <div class="flex flex-col gap-2 sm:flex-row">
              <Show when={store.isActiveScheduler && store.scheduleHeld}>
                <button type="button" onClick={resume} class="btn btn-accent flex-1">
                  <i class="fa-solid fa-play" />
                  Resume now
                </button>
              </Show>
              <button
                type="button"
                onClick={toggle}
                class={`btn flex-1 ${store.isActiveScheduler ? "btn-danger" : "btn-accent"}`}
              >
                <i class={`fa-solid ${store.isActiveScheduler ? "fa-stop" : "fa-play"}`} />
                {store.isActiveScheduler ? "Stop scheduler" : "Start scheduler"}
              </button>
            </div>
          </Show>
        </div>
      }
      sidebar={
        <div class="space-y-3">
          <h3 class="section-title">About</h3>
          <p class="text-sm text-muted">
            The schedule runs on the device and keeps going when this page is closed.
          </p>
          <p class="text-sm text-muted">
            Set times use the time zone from the settings. A plugin you pick yourself stays until
            the next set time.
          </p>
          <Show when={store.isActiveScheduler}>
            <ResetScheduleButton />
          </Show>
        </div>
      }
    />
  );
};

export default Scheduler;

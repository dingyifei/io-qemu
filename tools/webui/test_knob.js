// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 the io-qemu authors
// Appended to the actual HTML's pure controller code by test_webui.py.
// Built-in Node assertions only; no dependencies, browser, network or emulator.
const assert = require("node:assert/strict");
const OK = () => ({ok:true, reply:"ok 9007199254740993", ns:"9007199254740993"});
function fixture(options = {}) {
  const calls = [];
  let fixed = options.fixed === undefined ? 400 : options.fixed;
  const transport = {
    hello: async () => {
      calls.push(["hello"]);
      return {ok:true, knob_step:options.unknown ? null : fixed};
    },
    step: async n => {
      calls.push(["step", n]);
      if (options.stepThrow) throw new Error(options.stepThrow);
      if (options.stepError) return {ok:false, error:options.stepError};
      if (options.legacy) return {ok:false, error:"usage-knob-+1-or--1"};
      if (options.ack !== undefined) return options.ack;
      fixed = n;
      return {ok:true, step:n};
    },
    action: async name => {
      calls.push(["action", name]);
      if (options.action) return options.action(name);
      return OK();
    }
  };
  return {calls, transport};
}
async function httpCase(mode) {
  const origin = process.argv[3];
  assert(/^http:\/\/127\.0\.0\.1:[0-9]+$/.test(origin), "test loopback origin required");
  async function ask(path, body) {
    const options = body === undefined ? {} : {method:"POST",
      headers:{"Origin":origin, "Content-Type":"application/json"},
      body:JSON.stringify(body)};
    const reply = await fetch(origin + path, options);
    const data = await reply.json();
    if (!reply.ok) throw new Error(data.error);
    return data;
  }
  const c = new KnobController({
    hello:() => ask("/api/hello"),
    step:counts => ask("/api/step", {counts}),
    action:action => ask("/api/action", {action})
  }, mode === "partial" ? 300 : 250);
  await c.connect();
  if (mode === "partial") {
    await assert.rejects(c.click("knob+1"), /Partial knob batch/);
    assert.equal(c.progress.completed, 1);
    assert.equal(c.progress.attempted, 2);
    assert.equal(c.progress.appliedCounts, 100);
    assert.equal(c.progress.attemptedCounts, 200);
    await c.tail;
    return;
  }
  for (const direction of ["knob+1", "knob-1"]) {
    await c.click(direction);
    const sign = direction === "knob+1" ? 1 : -1;
    assert.equal(c.progress.completed, mode === "legacy" ? 3 : 1);
    assert.equal(c.progress.appliedCounts, sign * (mode === "legacy" ? 300 : 250));
  }
}
const cases = {
  "http-modern":() => httpCase("modern"),
  "http-legacy":() => httpCase("legacy"),
  "http-partial":() => httpCase("partial"),
  storage: async () => {
    const blocked = () => {throw new Error("denied");};
    assert.equal(loadPreference(blocked).counts, 400);
    assert.match(savePreference(blocked, 800), /blocked/);
    for (const raw of ["garbage", "", "1.5", "0", "2048", "true", "1e2", "NaN"]) {
      assert.equal(loadPreference(() => ({getItem:() => raw})).counts, 400);
      assert.match(loadPreference(() => ({getItem:() => raw})).note, /Invalid/);
    }
    assert.equal(loadPreference(() => ({getItem:() => null})).counts, 400);
    let saved;
    const storage = {getItem:() => "800", setItem:(key, value) => {saved = [key, value];}};
    assert.equal(loadPreference(() => storage).counts, 800);
    savePreference(() => storage, 200);
    assert.deepEqual(saved, [STORAGE_KEY, "200"]);
    assert.equal(angleLabel(400), "about 120°");
    assert.equal(angleLabel(50), "about 15°");
    for (const n of [1, 50, 100, 200, 400, 800, 2047]) assert(validCounts(n));
    for (const n of [true, false, 0, 2048, 1.5, "400", NaN, Infinity, null])
      assert(!validCounts(n));
    for (const s of ["1.5", "1e2", "-1", "", " 400 "]) assert.equal(parseCounts(s), null);
  },
  modern: async () => {
    const f = fixture();
    const c = new KnobController(f.transport, 400);
    await c.connect();
    assert.deepEqual(f.calls, [["hello"]]); // No redundant setter on equal hello.
    assert.equal(c.confirmedStep, null); // Hello must never masquerade as a validated setter.
    assert.equal(c.mode, "reported");
    for (const n of [1, 50, 100, 200, 400, 800, 2047]) {
      await c.change(n);
      assert.equal(c.confirmedStep, n);
      await c.click("knob+1");
      assert.equal(c.progress.appliedCounts, n);
    }
    assert.deepEqual(f.calls.slice(-2), [["step", 2047], ["action", "knob+1"]]);
    const other = fixture({fixed:100});
    const separate = new KnobController(other.transport, 800);
    await separate.connect();
    assert.deepEqual(other.calls, [["hello"], ["step", 800]]);
    assert.equal(separate.confirmedStep, 800);
    assert.equal(c.desired, 2047); // No server/global browser preference.
  },
  legacy: async () => {
    const f = fixture({legacy:true, fixed:100});
    const c = new KnobController(f.transport, 250);
    await c.connect();
    assert.equal(c.mode, "legacy");
    assert.equal(c.confirmedStep, null);
    await c.click("knob+1");
    assert.equal(c.progress.completed, 3); // Round half up: 250 / 100 -> 3.
    assert.equal(c.progress.appliedCounts, 300);
    await c.click("knob-1");
    assert.equal(c.progress.appliedCounts, -300);
    assert.deepEqual(f.calls.filter(x => x[0] === "action").map(x => x[1]),
      ["knob+1", "knob+1", "knob+1", "knob-1", "knob-1", "knob-1"]);
    await c.change(50);
    await c.click("knob+1");
    assert.equal(c.progress.completed, 1);
    assert.equal(c.progress.appliedCounts, 100);
    assert.match(legacyPlan(50, 100).warning, /Cannot reduce/);
    assert.match(legacyPlan(50, 100).warning, /100 counts \(about 30°\)/);
    assert.equal(legacyPlan(2047, 1).repeats, 2047); // No cap/count drop.
    const maximum = fixture({legacy:true, fixed:1});
    const m = new KnobController(maximum.transport, 2047);
    await m.connect();
    await m.click("knob+1");
    assert.equal(m.progress.completed, 2047);
    assert.equal(maximum.calls.filter(x => x[0] === "action").length, 2047);
    const unknown = fixture({legacy:true, unknown:true});
    const u = new KnobController(unknown.transport, 800);
    await u.connect();
    await assert.rejects(u.click("knob+1"), /base step unknown/);
    assert.equal(unknown.calls.filter(x => x[0] === "action").length, 0);
  },
  failures: async () => {
    for (const stepError of ["busy queue-full", "not-running", "unknown-command",
                              "usage-crown-down|up|press|long"]) {
      const f = fixture({stepError});
      const c = new KnobController(f.transport, 800);
      await assert.rejects(c.connect(), new RegExp(stepError.split(" ")[0].replaceAll("|", "\\|")));
      await assert.rejects(c.click("knob+1"), /No automatic retry/);
      assert.equal(c.mode, "error");
      assert.equal(c.confirmedStep, null);
      assert.equal(f.calls.filter(x => x[0] === "step").length, 1);
      assert.equal(f.calls.filter(x => x[0] === "action").length, 0);
    }
    for (const stepThrow of ["socket timeout", "disconnected"]) {
      const f = fixture({stepThrow});
      const c = new KnobController(f.transport, 800);
      await assert.rejects(c.connect());
      await assert.rejects(c.click("knob+1"), /No automatic retry/);
      assert.equal(f.calls.filter(x => x[0] === "step").length, 1);
      assert.notEqual(c.mode, "legacy");
    }
    for (const ack of [{ok:true, ns:"800"}, {ok:true, step:400}, {ok:true, step:800.5}]) {
      const f = fixture({ack});
      const c = new KnobController(f.transport, 800);
      await assert.rejects(c.connect(), /acknowledgement/);
      assert.equal(c.confirmedStep, null);
      assert.equal(c.mode, "error");
    }
  },
  partial: async () => {
    for (const direction of ["knob+1", "knob-1"]) {
      for (const uncertain of [false, true]) {
        let attempt = 0;
        const f = fixture({legacy:true, fixed:100, action:async () => {
          if (++attempt === 2) {
            if (uncertain) throw new Error("socket timeout");
            return {ok:false, error:"not-running"};
          }
          return OK();
        }});
        const c = new KnobController(f.transport, 300);
        await c.connect();
        await assert.rejects(c.click(direction), /Partial knob batch/);
        const sign = direction === "knob+1" ? 1 : -1;
        assert.equal(c.progress.completed, 1);
        assert.equal(c.progress.attempted, 2);
        assert.equal(c.progress.appliedCounts, sign * 100);
        assert.equal(c.progress.attemptedCounts, sign * 200);
        assert.equal(c.progress.uncertain, uncertain);
        await c.tail;
        assert.equal(attempt, 2); // No retry of either completed or uncertain attempt.
        assert.equal(f.calls.filter(x => x[0] === "step").length, 1);
      }
    }
  },
  ordering: async () => {
    const f = fixture();
    const states = [];
    const c = new KnobController(f.transport, 400,
      state => states.push([state.desired, state.confirmedStep]));
    await c.connect();
    const originalStep = f.transport.step;
    let release, entered;
    const started = new Promise(resolve => {entered = resolve;});
    f.transport.step = async n => {
      if (n === 100) {
        f.calls.push(["step", n]);
        entered();
        return new Promise(resolve => {release = () => resolve({ok:true, step:n});});
      }
      return originalStep(n);
    };
    const first = c.change(100);
    await started;
    const obsolete = c.change(200);
    const reconnect = c.connect();
    const latest = c.change(800);
    const click = c.click("knob-1");
    release();
    await Promise.all([first, obsolete, reconnect, latest, click]);
    assert(!f.calls.some(x => x[0] === "step" && x[1] === 200));
    assert.equal(c.desired, 800);
    assert.equal(c.confirmedStep, 800);
    assert(!states.some(([desired, confirmed]) => desired === 800 && confirmed === 100));
    assert.deepEqual(f.calls.slice(-3), [["hello"], ["step", 800], ["action", "knob-1"]]);
    // Rapid presets queued before execution coalesce; queued input uses newest preference.
    const a = c.change(50), b = c.change(100), d = c.change(200);
    const input = c.click("knob+1");
    await Promise.all([a, b, d, input]);
    assert.deepEqual(f.calls.slice(-2), [["step", 200], ["action", "knob+1"]]);
    assert.equal(c.progress.appliedCounts, 200);
  },
  batch_order: async () => {
    const f = fixture({legacy:true, fixed:100});
    const c = new KnobController(f.transport, 300);
    await c.connect();
    let release, entered;
    const started = new Promise(resolve => {entered = resolve;});
    let n = 0;
    f.transport.action = async name => {
      f.calls.push(["action", name]);
      if (++n === 1) {
        entered();
        await new Promise(resolve => {release = resolve;});
      }
      return OK();
    };
    const click = c.click("knob+1");
    await started;
    const changed = c.change(50);
    assert.equal(c.desired, 50);
    assert.equal(c.confirmedStep, null);
    release();
    await Promise.all([click, changed]);
    assert.equal(c.progress.appliedCounts, 300); // Started batch keeps its explicit snapshot.
    assert.deepEqual(f.calls.slice(-4),
      [["action", "knob+1"], ["action", "knob+1"], ["action", "knob+1"], ["step", 50]]);
  }
};
(async () => {
  const name = process.argv[2];
  assert(name in cases, "unknown test scenario");
  await cases[name]();
  console.log("Knob controller scenario passed: " + name);
})().catch(error => {console.error(error); process.exitCode = 1;});

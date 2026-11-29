/*---------------------------------------------------------------------------------------------
 *  Copyright (c) Microsoft Corporation. All rights reserved.
 *  Licensed under the MIT License. See License.txt in the project root for license information.
 *--------------------------------------------------------------------------------------------*/

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const { setTimeout: delay } = require('node:timers/promises');

async function test() {
  const keymap = require('../index');
  const setMap = (layout, ...options) => execFileSync('setxkbmap', ['-layout', layout, '-option', '', ...options]);
  // Creating a master may itself reset the root window's rules property.
  execFileSync('xinput', ['create-master', 'extra']);
  const extra = execFileSync('xinput', ['list', '--id-only', 'extra keyboard'], { encoding: 'utf8' }).trim();
  setMap('us');

  const changes = [];
  keymap.onDidChangeKeyboardLayout(() => {
    changes.push({ layout: keymap.getCurrentKeyboardLayout(), caps: keymap.getKeyMap().CapsLock.value });
  });
  async function expectChange(predicate, message) {
    const deadline = Date.now() + 5000;
    while (!changes.some(predicate)) {
      assert.ok(Date.now() < deadline, message);
      await delay(50);
    }
  }

  // The listener subscribes on a background thread. Change layouts until it is listening.
  const deadline = Date.now() + 5000;
  let french = false;
  while (changes.length === 0) {
    assert.ok(Date.now() < deadline, 'Listener did not observe a keymap replacement');
    french = !french;
    setMap(french ? 'fr' : 'us');
    await delay(50);
  }

  const layout = keymap.getCurrentKeyboardLayout().layout;
  for (const [options, expected] of [[['-option', 'caps:escape'], '\x1b'], [[], '']]) {
    changes.length = 0;
    setMap(layout, ...options);
    await expectChange(change => change.layout.group === 0 && change.caps === expected && change.layout.options === (options[1] || ''),
      `No keymap notification for options ${JSON.stringify(options)}`);
  }

  // Reinstall the same map, including the same rules property, as on a device switch.
  await delay(150);
  changes.length = 0;
  for (let i = 0; i < 3; i++) {
    setMap(layout);
    await delay(100);
  }
  assert.deepEqual(changes, []);

  const map = execFileSync('setxkbmap', ['-layout', layout, '-option', 'caps:escape', '-print']);
  execFileSync('xkbcomp', ['-w', '0', '-i', extra, '-', process.env.DISPLAY], { input: map });
  const extraMap = execFileSync('xkbcomp', ['-w', '0', '-i', extra, '-xkb', process.env.DISPLAY, '-'], { encoding: 'utf8' });
  assert.match(extraMap, /key <CAPS>\s*\{[^}]*\bEscape\b/);
  await delay(150);
  assert.deepEqual(changes, [], 'A different master keyboard should not invalidate the core map');

  execFileSync('xkbcomp', ['-w', '0', '-', process.env.DISPLAY], { input: map });
  await expectChange(change => change.caps === '\x1b' && change.layout.options === '', 'No notification for a map-only change');

  // setxkbmap can write the rules separately, after consumers have already read the new map.
  changes.length = 0;
  execFileSync('xprop', ['-root', '-f', '_XKB_RULES_NAMES', '8s', '-set', '_XKB_RULES_NAMES', 'test-rules']);
  await expectChange(change => change.layout.rules === 'test-rules' && change.caps === '\x1b', 'No notification for a rules-only change');
}

if (process.argv[2] === '--isolated') {
  // The registered native listener keeps the event loop alive.
  test().then(() => process.exit(0), error => {
    console.error(error);
    process.exit(1);
  });
} else {
  // Never run setxkbmap on the developer's desktop.
  execFileSync('xvfb-run', ['-a', '-s', '-noreset -nolisten tcp', process.execPath, __filename, '--isolated'], {
    env: { ...process.env, NATIVE_KEYMAP_BACKEND: 'x11' }, stdio: 'inherit'
  });
}

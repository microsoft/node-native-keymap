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
  setMap('us');

  const changes = [];
  keymap.onDidChangeKeyboardLayout(() => {
    changes.push({ group: keymap.getCurrentKeyboardLayout().group, caps: keymap.getKeyMap().CapsLock.value });
  });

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
    const deadline = Date.now() + 5000;
    while (!changes.some(change => change.group === 0 && change.caps === expected)) {
      assert.ok(Date.now() < deadline, `No keymap notification for options ${JSON.stringify(options)}`);
      await delay(50);
    }
  }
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

// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

import { execFileSync } from 'node:child_process';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const corePlatforms = [
  'alpine-static', 'android', 'debian', 'debian-static', 'fedora', 'macos',
  'macos-static', 'manylinux', 'ubuntu', 'windows', 'windows-msvc',
];

const pluginPlatforms = [
  'macos_x86_64', 'macos_arm64', 'manylinux_2_28_x86_64', 'manylinux_2_28_aarch64',
  'ubuntu2004_x86_64', 'ubuntu2004_cuda11', 'ubuntu2004_cuda12', 'ubuntu_latest',
];

export function pullRequestScope(paths) {
  if (!paths.length) return {};
  if (paths.every(path => /^\.github\/requirements\/black\.(in|txt)$/.test(path))) {
    return { black_only: true };
  }

  const files = paths.filter(path => path !== '.github/workflows/README.md');
  if (!files.length) return {};

  const extensions = new Map([
    ['.github/workflows/reusable-build-extensions-on-linux.yml', 'linux'],
    ['.github/workflows/reusable-build-extensions-on-macos.yml', 'macos'],
    ['.github/scripts/check_plugin_package.sh', 'wasmedge_stablediffusion'],
  ]);
  if (files.every(path => extensions.has(path))) {
    return { extensions: files.map(path => extensions.get(path)) };
  }

  const platforms = [];
  for (const file of files) {
    if (file === '.github/workflows/wasi-testsuite.yml') continue;
    const platform = corePlatforms.find(name =>
      file === '.github/workflows/reusable-build-on-' + name + '.yml');
    if (!platform) return {};
    platforms.push(platform);
  }
  return platforms.length ? { platforms } : {};
}

export function selectPlugins(plugins, filters, tag) {
  const platform = tag.startsWith('macos_') ? 'macos' : 'linux';
  return plugins
    .filter(({ plugin, platforms }) => platforms.includes(tag) &&
      (filters.includes('all') || filters.includes(platform) ||
       filters.includes(plugin) || filters.includes(plugin.split('-')[0])))
    .map(({ platforms, ...entry }) => entry);
}

function changedPaths() {
  try {
    const { pull_request: pr } = JSON.parse(readFileSync(process.env.GITHUB_EVENT_PATH));
    const diff = execFileSync('git', [
      'diff', '--no-renames', '--name-only', '-z', pr.base.sha + '...' + pr.head.sha,
    ], { encoding: 'utf8' });
    return diff.split('\0').filter(Boolean);
  } catch {
    console.error('::warning::Unable to read the PR diff. Keeping the usual build matrix.');
    return [];
  }
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  if (process.argv[2] === 'scope') {
    const scope = pullRequestScope(changedPaths());
    for (const [key, value] of Object.entries(scope)) {
      console.log(key + '=' + JSON.stringify(value));
    }
  } else if (process.argv[2] === 'matrix') {
    const { plugins } = JSON.parse(readFileSync('.github/workflows/matrix-extensions.json'));
    const filters = JSON.parse(process.env.FILTERS);
    for (const tag of pluginPlatforms) {
      console.log(tag + '=' + JSON.stringify(selectPlugins(plugins, filters, tag)));
    }
  }
}

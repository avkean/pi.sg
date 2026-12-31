import fs from 'node:fs/promises';
import { fileURLToPath } from 'node:url';
import { dirname, resolve } from 'node:path';
import { execFileSync } from 'node:child_process';
import { build } from 'esbuild';
const root = new URL('./', import.meta.url);
await fs.mkdir(new URL('dist/', root), { recursive: true });
const headers =
  process.env.PI_NODE_HEADERS ??
  resolve(dirname(process.execPath), '../include/node');
await fs.access(resolve(headers, 'node_api.h')).catch(() => {
  throw Error(
    'Node headers not found. Set PI_NODE_HEADERS to the directory containing node_api.h.'
  );
});
const neuralBackend = process.env.PI_NEURAL_BACKEND ?? 'auto';
const fflateLicense = await fs.readFile(
  new URL('licenses/fflate-MIT.txt', root),
  'utf8'
);
const licenseBanner = `/*! fflate\n${fflateLicense.replaceAll('*/', '* /')}*/`;
if (!['auto', 'scalar', 'avx2'].includes(neuralBackend))
  throw Error('PI_NEURAL_BACKEND must be auto, scalar, or avx2.');
if (
  neuralBackend === 'avx2' &&
  (process.platform !== 'linux' || process.arch !== 'x64')
)
  throw Error('The forced AVX2 backend requires Linux x64.');
for (const [source, name] of [
  ['predict/native/files', 'files'],
  ['predict/native/context', 'context'],
  ['predict/native/neural', 'neural'],
  ['predict/native/mixer', 'mixer'],
  ['mixed2/native/mixed2', 'mixed2']
]) {
  execFileSync(
    process.env.CXX || 'c++',
    [
      '-O3',
      '-std=c++17',
      '-fno-fast-math',
      '-ffp-contract=off',
      ...(name === 'neural' && neuralBackend !== 'auto'
        ? [`-DPI_NEURAL_FORCE_${neuralBackend.toUpperCase()}=1`]
        : []),
      ...(process.platform === 'darwin'
        ? ['-bundle', '-undefined', 'dynamic_lookup']
        : ['-shared', '-fPIC']),
      '-I',
      headers,
      fileURLToPath(new URL(`codecs/${source}.cc`, root)),
      '-o',
      fileURLToPath(new URL(`dist/${name}.node`, root))
    ],
    { stdio: 'inherit' }
  );
}
for (const name of ['app', 'worker']) {
  await build({
    entryPoints: [fileURLToPath(new URL(`src/${name}.mjs`, root))],
    outfile: fileURLToPath(new URL(`dist/${name}.js`, root)),
    bundle: true,
    format: 'esm',
    platform: 'browser',
    target: 'es2022',
    minify: true,
    legalComments: 'eof',
    banner: { js: licenseBanner }
  });
}
console.log('Built Pi.');

// Bundle the current corrected SVG into a self-contained preview that works from file://.
import {readFile, writeFile} from 'node:fs/promises';
import {dirname, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const asset = resolve(root, 'assets/boot');
const [template, svg, motion] = await Promise.all([
  readFile(resolve(asset, 'preview.template.html'), 'utf8'),
  readFile(resolve(asset, 'reference/emblem-fit-closed.svg'), 'utf8'),
  readFile(resolve(asset, 'preview-animation.js'), 'utf8')
]);
const html = template.replace('<!-- BOOT_SVG -->', () => svg.trim())
  .replace('/* BOOT_MOTION */', () => motion);
const destination = resolve(asset, 'preview.html');
await writeFile(destination, html, 'utf8');
console.log(`Built self-contained SVG preview: ${destination}`);

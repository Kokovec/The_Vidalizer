import { defineConfig } from 'vite';
import { svelte } from '@sveltejs/vite-plugin-svelte';

// `npm run dev` serves the UI with live reload and forwards the API to a running
// vidalizer-server; `npm run build` writes dist/, which the server serves itself.
const server = process.env.VIDALIZER_SERVER ?? '127.0.0.1:8080';

export default defineConfig({
  plugins: [svelte()],
  server: {
    proxy: {
      '/api': `http://${server}`,
      '/ws': { target: `ws://${server}`, ws: true },
    },
  },
  build: { outDir: 'dist', emptyOutDir: true },
});

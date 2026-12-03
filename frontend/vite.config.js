import { defineConfig } from 'vite';

// Combined project: the built page is served by the Flask server at /rider/
// (npm run build -> dist/). During "npm run dev", /api is forwarded to Flask on port 5000.
export default defineConfig({
  base: '/rider/',
  server: {
    proxy: {
      '/api': 'http://127.0.0.1:5000',
      '/health': 'http://127.0.0.1:5000',
    },
  },
});

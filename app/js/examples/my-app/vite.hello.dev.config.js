import react from '@vitejs/plugin-react'
import { defineConfig } from 'vite'
import { resolve } from 'node:path'

export default defineConfig({
  mode: 'development',
  plugins: [react()],
  build: {
    target: 'es2015',
    outDir: 'dist-hello-dev',
    emptyOutDir: true,
    minify: false,
    rollupOptions: {
      input: resolve(process.cwd(), 'hello.html'),
    },
  },
})

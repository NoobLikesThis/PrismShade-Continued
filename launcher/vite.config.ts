import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";

// Tauri loads the dev server on a fixed port, and the production build goes to out/, beside the
// other build products.
export default defineConfig({
   plugins: [react()],
   clearScreen: false,
   server: {
      port: 1422,
      strictPort: true,
   },
   build: {
      outDir: "../out/launcher/dist",
      emptyOutDir: true,
      target: "chrome105",
   },
});

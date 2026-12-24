import { defineConfig, devices } from "@playwright/test";

const serverMode = process.env["SKDB_TEST_SERVERS"];
const javaWebServer = (() => {
  if (!serverMode) {
    return [];
  }
  switch (serverMode) {
    case "all":
      return [
        {
          command:
            "rm -f ./build/dbs/*.db ./build/dbs/*.db.* ./build/dbs/*.schema && exec ./build/skdb-server --config ./build/skdb.conf --enable-dev-endpoints --mux-port 8090",
          url: "http://127.0.0.1:8110/health",
          reuseExistingServer: false,
        },
      ];
    case "server":
      return [
        {
          command:
            "rm -f ./build/dbs/*.db ./build/dbs/*.db.* ./build/dbs/*.schema && exec ./build/skdb-server --config ./build/skdb.conf --enable-dev-endpoints",
          url: "http://127.0.0.1:8110/health",
          reuseExistingServer: false,
        },
      ];
    case "mux":
      return [
        {
          command: "exec ./build/skdb-server --mux-only --mux-port 8090",
          url: "http://127.0.0.1:8090/health",
          reuseExistingServer: false,
        },
      ];
    default:
      throw new Error(
        `Invalid SKDB_TEST_SERVERS value: "${serverMode}" (expected "all", "server", or "mux")`,
      );
  }
})();

/**
 * See https://playwright.dev/docs/test-configuration.
 */
export default defineConfig({
  testDir: "./",
  testMatch: /.*\.play\.ts/,
  /* Run tests in files in parallel */
  fullyParallel: true,
  /* Fail the build on CI if you accidentally left test.only in the source code. */
  forbidOnly: !!process.env["CI"],
  /* Retry on CI only */
  retries: process.env["CI"] ? 2 : 0,
  /* The skdb-wasm job runs on cpu-16x48gi; allow CI to scale workers via
     PLAYWRIGHT_WORKERS while keeping 8 as the default. */
  workers: process.env["CI"]
    ? Number(process.env["PLAYWRIGHT_WORKERS"]) || 8
    : undefined,
  /* Reporter to use. See https://playwright.dev/docs/test-reporters */
  reporter: "html",
  /* Shared settings for all the projects below. See https://playwright.dev/docs/api/class-testoptions. */
  use: {
    /* Base URL to use in actions like `await page.goto('/')`. */
    baseURL: "http://127.0.0.1:8100",

    /* Collect trace when retrying the failed test. See https://playwright.dev/docs/trace-viewer */
    trace: "on-first-retry",
  },

  /* Configure projects for major browsers */
  projects: [
    {
      name: "client_nodejs",
      testMatch: /node.play.ts/,
    },
    {
      name: "server_nodejs",
      testMatch: /node.play.server.ts/,
    },
    {
      name: "mux_nodejs",
      testMatch: /node.play.mux.ts/,
    },
    {
      name: "client_chromium",
      use: { ...devices["Desktop Chrome"] },
      testMatch: /browser.play.ts/,
    },
    {
      name: "mux_chromium",
      use: { ...devices["Desktop Chrome"] },
      testMatch: /browser.play.mux.ts/,
    },
    {
      name: "client_firefox",
      use: { ...devices["Desktop Firefox"] },
      testMatch: /browser.play.ts/,
    },
    {
      name: "mux_firefox",
      use: { ...devices["Desktop Firefox"] },
      testMatch: /browser.play.mux.ts/,
    },

    // {
    //   name: 'webkit',
    //   use: { ...devices['Desktop Safari'] },
    //   testMatch: /browser.play.ts/,
    // },

    /* Test against mobile viewports. */
    // {
    //   name: 'Mobile Chrome',
    //   use: { ...devices['Pixel 5'] },
    // },
    // {
    //   name: 'Mobile Safari',
    //   use: { ...devices['iPhone 12'] },
    // },

    /* Test against branded browsers. */
    // {
    //   name: 'Microsoft Edge',
    //   use: { ...devices['Desktop Edge'], channel: 'msedge' },
    // },
    // {
    //   name: 'Google Chrome',
    //   use: { ..devices['Desktop Chrome'], channel: 'chrome' },
    // },
  ],

  /* Run local dev/test servers before starting tests and stop them on exit */
  webServer: [
    {
      command: "node ./dist/static-server.js 8100",
      port: 8100,
      reuseExistingServer: true,
    },
    ...javaWebServer,
  ],
});

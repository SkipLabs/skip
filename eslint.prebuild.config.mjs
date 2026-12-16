import config from "@skiplabs/eslint-config";

export default [
  ...config,
  {
    languageOptions: {
      parserOptions: {
        projectService: false,
        project: "./tsconfig.prebuild.json",
        tsconfigRootDir: import.meta.dirname,
      },
    },
  },
];

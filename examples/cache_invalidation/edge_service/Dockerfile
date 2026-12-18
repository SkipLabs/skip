FROM node:22.13.1-alpine3.21
WORKDIR /app
RUN npm install -g --ignore-scripts pnpm@10.26.1
COPY package.json pnpm-lock.yaml pnpm-workspace.yaml ./
RUN pnpm install --frozen-lockfile --ignore-scripts
COPY . .
RUN pnpm run build
EXPOSE 8080 8081
HEALTHCHECK --interval=10s --timeout=1s --retries=10 CMD wget --spider http://localhost:8081/healthz
CMD ["pnpm", "start"]

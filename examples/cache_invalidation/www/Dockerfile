FROM node:22.13.1-alpine3.21 AS build
WORKDIR /build
RUN npm install -g --ignore-scripts pnpm@10.26.1
COPY package.json pnpm-lock.yaml pnpm-workspace.yaml ./
RUN pnpm install --frozen-lockfile --ignore-scripts
COPY . .
RUN pnpm run build

FROM nginx:1.27.3-alpine
WORKDIR /app
COPY --from=build /build/dist /usr/share/nginx/html

HEALTHCHECK --interval=10s --timeout=1s --retries=10 CMD curl --fail http://localhost/ || exit 1
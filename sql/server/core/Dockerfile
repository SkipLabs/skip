FROM eclipse-temurin:21

# Copy Gradle wrapper and build configs first (changes rarely)
COPY sql/server/gradlew sql/server/gradle.properties /skdb/sql/server/
COPY sql/server/gradle/ /skdb/sql/server/gradle/
COPY sql/server/build.gradle.kts sql/server/settings.gradle.kts /skdb/sql/server/
COPY sql/server/core/build.gradle.kts /skdb/sql/server/core/
COPY sql/server/dev/build.gradle.kts /skdb/sql/server/dev/
COPY sql/server/pg/build.gradle.kts /skdb/sql/server/pg/

WORKDIR /skdb/sql/server/core

# Download dependencies (cached unless build.gradle.kts changes)
RUN --mount=type=cache,target=/root/.gradle,sharing=locked \
    ../gradlew dependencies --no-daemon --console plain

# Copy only core Kotlin sources so edits to deploy/, dev/, pg/, test/, or
# Dockerfiles do not invalidate the Gradle build.
COPY sql/server/core/src/ /skdb/sql/server/core/src/

# Build
RUN --mount=type=cache,target=/root/.gradle,sharing=locked \
    ../gradlew build --no-daemon --console plain

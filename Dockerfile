# Combined Cloud Run image: TinyDB C++23 core + TinyDB-Net Java 25 server + tdb-net Next.js UI

# Stage 1: Build libtinydb.so (C++23)
FROM ubuntu:24.04 AS native-builder
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake g++-14 ninja-build && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY include/ ./include/
COPY src/ ./src/
COPY main.cpp ./
COPY docs/ ./docs/
RUN find /src -exec touch {} + \
    && cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=g++-14 \
    -DBUILD_TESTING=OFF -DTINYDB_BUILD_BENCHMARKS=OFF -DTINYDB_BUILD_EXAMPLES=OFF \
    && cmake --build build --target tinydb_shared -j

# Stage 2: Build tinydb-server.jar (Java 25)
FROM eclipse-temurin:25-jdk AS java-builder
RUN apt-get update && apt-get install -y --no-install-recommends maven && rm -rf /var/lib/apt/lists/*
WORKDIR /src/tinydb-net
COPY tinydb-net/ .
RUN mvn -B -DskipTests package

RUN jlink \
    --add-modules java.base,java.logging,java.sql,java.naming,java.security.jgss,jdk.crypto.ec \
    --strip-debug --no-man-pages --no-header-files --compress=zip-6 \
    --output /opt/jre-minimal

# Stage 3: Build tdb-net Next.js standalone app
FROM node:22-bookworm-slim AS web-builder
WORKDIR /src/tdb-net
COPY tdb-net/package.json tdb-net/package-lock.json ./
RUN npm ci
COPY tdb-net/ ./
ARG NEXT_PUBLIC_FIREBASE_API_KEY=""
ARG NEXT_PUBLIC_FIREBASE_AUTH_DOMAIN=""
ARG NEXT_PUBLIC_FIREBASE_PROJECT_ID=""
ARG NEXT_PUBLIC_FIREBASE_STORAGE_BUCKET=""
ARG NEXT_PUBLIC_FIREBASE_MESSAGING_SENDER_ID=""
ARG NEXT_PUBLIC_FIREBASE_APP_ID=""
ENV NEXT_TELEMETRY_DISABLED=1 \
    NEXT_PUBLIC_FIREBASE_API_KEY=${NEXT_PUBLIC_FIREBASE_API_KEY} \
    NEXT_PUBLIC_FIREBASE_AUTH_DOMAIN=${NEXT_PUBLIC_FIREBASE_AUTH_DOMAIN} \
    NEXT_PUBLIC_FIREBASE_PROJECT_ID=${NEXT_PUBLIC_FIREBASE_PROJECT_ID} \
    NEXT_PUBLIC_FIREBASE_STORAGE_BUCKET=${NEXT_PUBLIC_FIREBASE_STORAGE_BUCKET} \
    NEXT_PUBLIC_FIREBASE_MESSAGING_SENDER_ID=${NEXT_PUBLIC_FIREBASE_MESSAGING_SENDER_ID} \
    NEXT_PUBLIC_FIREBASE_APP_ID=${NEXT_PUBLIC_FIREBASE_APP_ID}
RUN npm run build

# Stage 4: Combined runtime (ubuntu:24.04 + minimal jlink Java 25 JRE + Node.js 22 + libtinydb.so + Next.js)
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
    libstdc++6 ca-certificates && rm -rf /var/lib/apt/lists/* \
    && groupadd --system tinydb && useradd --system --gid tinydb --create-home tinydb \
    && mkdir -p /opt/tinydb/lib /data/.tinydb /app \
    && chown -R tinydb:tinydb /opt/tinydb /data /app

COPY --from=java-builder /opt/jre-minimal /opt/jre-minimal
COPY --from=web-builder /usr/local/bin/node /usr/local/bin/node
ENV PATH="/opt/jre-minimal/bin:${PATH}"

WORKDIR /opt/tinydb
COPY --from=native-builder /src/build/libtinydb.so /opt/tinydb/lib/libtinydb.so
COPY --from=java-builder /src/tinydb-net/tinydb-server/target/tinydb-server-0.1.0-SNAPSHOT.jar /opt/tinydb/tinydb-server.jar

WORKDIR /app
COPY --from=web-builder /src/tdb-net/.next/standalone ./
COPY --from=web-builder /src/tdb-net/.next/static ./.next/static
COPY --from=web-builder /src/tdb-net/public ./public

COPY docker/entrypoint.sh /opt/tinydb/entrypoint.sh
RUN chmod +x /opt/tinydb/entrypoint.sh && chown -R tinydb:tinydb /opt/tinydb /app /data \
    && node -v && java -version && ldd /opt/tinydb/lib/libtinydb.so

USER tinydb

ENV NODE_ENV=production \
    NEXT_TELEMETRY_DISABLED=1 \
    TINYDB_HOSTED=true \
    TINYDB_HOST=127.0.0.1 \
    TINYDB_PORT=9090 \
    TINYDB_AUTH_DIR=/data/.tinydb \
    FIREBASE_PROJECT_ID=vlyxir-96a0b \
    TINYDB_STORAGE_BUCKET=vlyxir-96a0b.firebasestorage.app \
    PORT=8080

EXPOSE 8080
ENTRYPOINT ["/opt/tinydb/entrypoint.sh"]

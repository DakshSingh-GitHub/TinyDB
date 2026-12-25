# Multi-stage build for the shippable TinyDB-Net Java service
FROM ubuntu:24.04 AS native-builder
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake g++-14 ninja-build && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=g++-14 -DBUILD_TESTING=OFF -DTINYDB_BUILD_BENCHMARKS=OFF -DTINYDB_BUILD_EXAMPLES=OFF \
    && cmake --build build --target tinydb_shared -j

FROM maven:3.9.9-eclipse-temurin-25 AS java-builder
WORKDIR /src/tinydb-net
COPY tinydb-net/ .
RUN mvn -B -DskipTests package

FROM eclipse-temurin:25-jre
RUN groupadd --system tinydb && useradd --system --gid tinydb --create-home tinydb \
    && mkdir -p /opt/tinydb/lib /data && chown -R tinydb:tinydb /opt/tinydb /data
WORKDIR /opt/tinydb
COPY --from=native-builder /src/build/libtinydb.so /opt/tinydb/lib/libtinydb.so
COPY --from=java-builder /src/tinydb-net/tinydb-server/target/tinydb-server-0.1.0-SNAPSHOT.jar /opt/tinydb/tinydb-server.jar
USER tinydb
VOLUME ["/data"]
EXPOSE 9090
ENTRYPOINT ["java", "--enable-native-access=ALL-UNNAMED", "-jar", "/opt/tinydb/tinydb-server.jar"]
CMD ["--db", "/data/tinydb.db", "--host", "0.0.0.0", "--port", "9090"]

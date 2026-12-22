FROM debian:trixie-slim AS packer
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates git default-jdk-headless
# NUSPacker (GPL-3.0) is built from a pinned commit and run as a separate program.
RUN git clone https://github.com/Maschell/nuspacker /src && cd /src && git checkout 91ae790dfcc5636fad2b0e1a2330c4f16cbd3228 \
 && mkdir /out && javac -nowarn -encoding UTF-8 -d /out $(find src/main/java -name '*.java') \
 && jar --create --file /nuspacker.jar --main-class com.tim.nuspacker.Starter -C /out .

# Debian instead of Home Assistant's Alpine base, because it packages wit for both processors.
FROM debian:trixie-slim
ARG TARGETARCH
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl default-jre-headless python3 python3-aiohttp python3-cryptography python3-pil python3-qrcode python3-requests wit \
 && rm -rf /var/lib/apt/lists/*
RUN set -e; case "${TARGETARCH:-$(dpkg --print-architecture)}" in \
      amd64) f=nodtool-linux-x86_64; h=ee8345c004248eb82a86dd0c6068e0fcf3dc75baf68d18fe949bf4589822f5a5 ;; \
      arm64) f=nodtool-linux-aarch64; h=33e801c0e4aee7e714ad84e89521f50e2f79005571b9d4779b695e44ea21ff99 ;; \
      *) echo "Unsupported processor"; exit 1 ;; esac; \
    curl -fsSL -o /usr/local/bin/nodtool "https://github.com/encounter/nod/releases/download/v2.0.0-alpha.12/$f"; \
    echo "$h  /usr/local/bin/nodtool" | sha256sum -c -; chmod 755 /usr/local/bin/nodtool
COPY --from=packer /nuspacker.jar /opt/nuspacker.jar
COPY server /opt/server
COPY integration /opt/integration
WORKDIR /opt/server
CMD ["python3", "-m", "wiibeam"]

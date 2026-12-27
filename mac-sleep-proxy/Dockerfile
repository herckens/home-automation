FROM docker.io/library/alpine:3.23@sha256:5dda816445facf5f7282dc7689a333278834c74265ba25db2e2eb90509e3a9dd AS build

RUN apk add --no-cache build-base ca-certificates curl git libevent-dev libevent-static linux-headers

WORKDIR /build
RUN curl --disable --fail --silent --show-error --proto '=https' --max-time 60 \
    https://codeload.github.com/apple-oss-distributions/mDNSResponder/tar.gz/d4658af3f5f291311c6aee4210aa6d39bda82bbe \
    --output source.tar.gz \
    && echo 'b1cd8ba3675caf7603d3c0910b5f1664b4c01c9a5e2e25db664218f894fe0b94  source.tar.gz' | sha256sum -c - \
    && tar -xzf source.tar.gz --strip-components=1 \
    && curl --disable --fail --silent --show-error --proto '=https' --max-time 60 \
        https://musl.libc.org/releases/musl-1.2.5.tar.gz \
        --output musl.tar.gz \
    && echo 'a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4  musl.tar.gz' | sha256sum -c - \
    && tar -xzf musl.tar.gz musl-1.2.5/COPYRIGHT \
    && curl --disable --fail --silent --show-error --proto '=https' --max-time 60 \
        https://raw.githubusercontent.com/libevent/libevent/release-2.1.13-stable/LICENSE \
        --output libevent-license \
    && echo 'ff02effc9b331edcdac387d198691bfa3e575e7d244ad10cb826aa51ef085670  libevent-license' | sha256sum -c -

COPY linux-sleep-proxy.patch ./
COPY LinuxSleepProxy.c LinuxSleepProxy.h LinuxSleepWebhook.c mDNSPosix/
RUN git apply --unidiff-zero linux-sleep-proxy.patch \
    && make -C mDNSPosix tls=no Daemon \
        CFLAGS='-I. -std=gnu17 -DUNICAST_DISABLED -Os' \
        LINKOPTS='-static -levent_extra -levent_pthreads -levent_core -pthread' STRIP='strip -s'

FROM scratch
COPY --from=build /build/LICENSE /licenses/mDNSResponder
COPY --from=build /build/musl-1.2.5/COPYRIGHT /licenses/musl
COPY --from=build /build/libevent-license /licenses/libevent
COPY --from=build /build/mDNSPosix/build/prod/mdnsd /mac-sleep-proxy
ENTRYPOINT ["/mac-sleep-proxy", "-debug"]

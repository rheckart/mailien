# syntax=docker/dockerfile:1

FROM golang:1.24-alpine AS builder

WORKDIR /src

RUN apk add --no-cache ca-certificates

COPY go.mod go.sum ./
RUN go mod download

COPY . .
RUN CGO_ENABLED=0 GOOS=linux go build -trimpath -ldflags="-s -w" -o /out/mailien-api ./cmd/mailien-api

FROM alpine:3.21

RUN apk add --no-cache ca-certificates tzdata \
 && adduser -D -u 10001 -H -s /sbin/nologin mailien \
 && mkdir -p /data \
 && chown mailien:mailien /data

COPY --from=builder /out/mailien-api /usr/local/bin/mailien-api

USER mailien

EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --retries=3 --start-period=10s \
  CMD ["/usr/local/bin/mailien-api", "--healthcheck"]

ENTRYPOINT ["/usr/local/bin/mailien-api"]

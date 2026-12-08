#!/usr/bin/env python3
"""Minimal S3-compatible mock server with strict AWS SigV4 verification.

Used only for local P3 verification of `s3_object_store_e2e_test` when docker/MinIO
is unavailable. Implements the subset the adapter uses:
  - PUT/GET/HEAD/DELETE object (path-style)
  - GET bucket?list-type=2 with prefix / max-keys / continuation-token pagination
  - SigV4 header validation (payload hash + signature), rejects on mismatch

No secrets are logged: only a one-line status per request without headers.
"""
import argparse
import base64
import hashlib
import hmac
import http.server
import sys
import threading
import urllib.parse
import xml.sax.saxutils as saxutils


class Store:
    def __init__(self):
        self.lock = threading.Lock()
        self.objects = {}  # key -> (bytes, monotonic timestamp)

    def put(self, key, data):
        with self.lock:
            self.objects[key] = (data, 1795000000.0)

    def get(self, key):
        with self.lock:
            return self.objects.get(key)

    def delete(self, key):
        with self.lock:
            self.objects.pop(key, None)

    def keys(self):
        with self.lock:
            return sorted(self.objects.keys())


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def hmac_sha256(key, msg):
    return hmac.new(key, msg, hashlib.sha256).digest()


def signing_key(secret, datestamp, region, service):
    key = ("AWS4" + secret).encode()
    key = hmac_sha256(key, datestamp.encode())
    key = hmac_sha256(key, region.encode())
    key = hmac_sha256(key, service.encode())
    return hmac_sha256(key, b"aws4_request")


def canonical_query(raw_query):
    pairs = urllib.parse.parse_qsl(raw_query, keep_blank_values=True)
    encoded = [
        (urllib.parse.quote(k, safe="-_.~"), urllib.parse.quote(v, safe="-_.~"))
        for k, v in pairs
    ]
    encoded.sort()
    return "&".join("%s=%s" % (k, v) for k, v in encoded)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "p3-s3-mock"
    # 请求头里含 Authorization/凭据，不能写日志。
    def log_message(self, fmt, *args):
        pass

    # ---- helpers -------------------------------------------------------
    def _read_body(self):
        length = self.headers.get("Content-Length")
        if length is None:
            return b""
        return self.rfile.read(int(length))

    def _verify_sig(self, body):
        auth = self.headers.get("Authorization", "")
        if not auth.startswith("AWS4-HMAC-SHA256 "):
            return "missing AWS4-HMAC-SHA256 Authorization"
        fields = {}
        for item in auth[len("AWS4-HMAC-SHA256 "):].split(","):
            item = item.strip()
            if "=" not in item:
                continue
            name, value = item.split("=", 1)
            fields[name] = value
        try:
            credential = fields["Credential"]
            signed_headers = fields["SignedHeaders"]
            signature = fields["Signature"]
        except KeyError:
            return "malformed Authorization"
        credential_parts = credential.split("/")
        if len(credential_parts) != 5:
            return "malformed Credential"
        access_key, datestamp, region, service, terminator = credential_parts
        if access_key != self.server.access_key or terminator != "aws4_request":
            return "unknown access key/terminator"
        if service != "s3":
            return "wrong service"

        split = urllib.parse.urlsplit(self.path)
        canonical_uri = split.path or "/"
        canonical_q = canonical_query(split.query)

        header_lines = []
        for name in signed_headers.split(";"):
            value = self.headers.get(name)
            if value is None:
                return "signed header missing: %s" % name
            header_lines.append("%s:%s\n" % (name.lower(), value.strip()))
        canonical_headers = "".join(header_lines)

        payload_header = self.headers.get("x-amz-content-sha256")
        if payload_header is None:
            return "missing x-amz-content-sha256"
        if payload_header not in ("UNSIGNED-PAYLOAD",) and not payload_header.startswith("STREAMING-"):
            if payload_header != sha256_hex(body):
                return "payload hash mismatch"
        amz_date = self.headers.get("x-amz-date")
        if amz_date is None:
            return "missing x-amz-date"

        canonical_request = "\n".join(
            [self.command, canonical_uri, canonical_q, canonical_headers, signed_headers, payload_header]
        )
        scope = "%s/%s/%s/aws4_request" % (datestamp, region, service)
        string_to_sign = "AWS4-HMAC-SHA256\n%s\n%s\n%s" % (
            amz_date,
            scope,
            sha256_hex(canonical_request.encode()),
        )
        expected = hmac.new(
            signing_key(self.server.secret, datestamp, region, service),
            string_to_sign.encode(),
            hashlib.sha256,
        ).hexdigest()
        if not hmac.compare_digest(expected, signature):
            return "signature mismatch"
        return None

    def _send(self, code, body=b"", content_type="application/xml"):
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)

    def _error(self, code, s3code, message):
        body = (
            '<?xml version="1.0" encoding="UTF-8"?>'
            "<Error><Code>%s</Code><Message>%s</Message></Error>"
            % (s3code, saxutils.escape(message))
        ).encode()
        self._send(code, body)

    def _bucket_and_key(self):
        path = urllib.parse.urlsplit(self.path).path
        if len(path) <= 1:
            return None, None
        parts = path[1:].split("/", 1)
        bucket = urllib.parse.unquote(parts[0])
        key = urllib.parse.unquote(parts[1]) if len(parts) > 1 else None
        return bucket, key

    # ---- routes --------------------------------------------------------
    def _dispatch(self):
        try:
            bucket, key = self._bucket_and_key()
            if bucket is None:
                return self._error(400, "InvalidRequest", "no bucket in path")
            if bucket != self.server.bucket:
                return self._error(404, "NoSuchBucket", "bucket not found")

            if key is None:
                return self._handle_bucket()
            return self._handle_object(key)
        except Exception as exc:  # noqa: BLE001 - test server: return 500 instead of crashing
            return self._error(500, "InternalError", str(exc))

    def _handle_bucket(self):
        body = self._read_body()
        signature_error = self._verify_sig(body)
        if signature_error:
            return self._error(403, "SignatureDoesNotMatch", signature_error)
        query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query, keep_blank_values=True)
        if query.get("list-type", [""])[0] != "2":
            return self._error(400, "InvalidRequest", "only list-type=2 is supported")
        prefix = query.get("prefix", [""])[0]
        try:
            max_keys = int(query.get("max-keys", ["1000"])[0])
        except ValueError:
            return self._error(400, "InvalidArgument", "bad max-keys")
        max_keys = max(1, min(max_keys, 1000))
        continuation = query.get("continuation-token", [""])[0]
        if continuation:
            try:
                start_after = base64.b64decode(continuation.encode()).decode()
            except Exception:
                return self._error(400, "InvalidArgument", "bad continuation-token")
        else:
            start_after = ""

        keys = [k for k in self.server.store.keys() if k.startswith(prefix) and k > start_after]
        page = keys[:max_keys]
        truncated = len(keys) > len(page)
        next_token = base64.b64encode(page[-1].encode()).decode() if truncated and page else ""

        contents = []
        for item in page:
            data, _mtime = self.server.store.get(item)
            contents.append(
                "<Contents><Key>%s</Key><Size>%d</Size>"
                "<LastModified>2026-11-28T09:00:00.000Z</LastModified><ETag>\"etag\"</ETag></Contents>"
                % (saxutils.escape(item), len(data))
            )
        body_xml = (
            '<?xml version="1.0" encoding="UTF-8"?>'
            '<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/">'
            "<Name>%s</Name><Prefix>%s</Prefix><KeyCount>%d</KeyCount>"
            "<MaxKeys>%d</MaxKeys><IsTruncated>%s</IsTruncated>%s%s</ListBucketResult>"
            % (
                saxutils.escape(self.server.bucket),
                saxutils.escape(prefix),
                len(page),
                max_keys,
                "true" if truncated else "false",
                "<NextContinuationToken>%s</NextContinuationToken>" % saxutils.escape(next_token)
                if next_token
                else "",
                "".join(contents),
            )
        ).encode()
        self._send(200, body_xml)

    def _handle_object(self, key):
        if self.command == "PUT":
            body = self._read_body()
            signature_error = self._verify_sig(body)
            if signature_error:
                return self._error(403, "SignatureDoesNotMatch", signature_error)
            self.server.store.put(key, body)
            self.send_response(200)
            self.send_header("ETag", '"etag"')
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return

        if self.command == "GET":
            signature_error = self._verify_sig(self._read_body())
            if signature_error:
                return self._error(403, "SignatureDoesNotMatch", signature_error)
            entry = self.server.store.get(key)
            if entry is None:
                return self._error(404, "NoSuchKey", "The specified key does not exist.")
            data, _mtime = entry
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Last-Modified", "Sat, 28 Nov 2026 09:00:00 GMT")
            self.send_header("ETag", '"etag"')
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)
            return

        if self.command == "HEAD":
            signature_error = self._verify_sig(b"")
            if signature_error:
                # HEAD 没有 body；用状态码表达（客户端会映射为 io error）
                self.send_response(403)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            entry = self.server.store.get(key)
            if entry is None:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            data, _mtime = entry
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Last-Modified", "Sat, 28 Nov 2026 09:00:00 GMT")
            self.send_header("ETag", '"etag"')
            self.send_header("Connection", "close")
            self.end_headers()
            return

        if self.command == "DELETE":
            signature_error = self._verify_sig(self._read_body())
            if signature_error:
                return self._error(403, "SignatureDoesNotMatch", signature_error)
            self.server.store.delete(key)
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return

        return self._error(405, "MethodNotAllowed", "unsupported method")

    def do_PUT(self):
        self._dispatch()

    def do_GET(self):
        self._dispatch()

    def do_HEAD(self):
        self._dispatch()

    def do_DELETE(self):
        self._dispatch()


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=19000)
    parser.add_argument("--bucket", default="bustub-e2e")
    parser.add_argument("--access-key", default="test")
    parser.add_argument("--secret-key", default="secret")
    args = parser.parse_args()

    server = Server(("127.0.0.1", args.port), Handler)
    server.bucket = args.bucket
    server.access_key = args.access_key
    server.secret = args.secret_key
    server.store = Store()
    print("S3_MOCK_READY port=%d bucket=%s sigv4=strict" % (args.port, args.bucket), flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()

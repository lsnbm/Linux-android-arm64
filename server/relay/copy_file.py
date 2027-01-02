import argparse
import http.client
import json
import os
import urllib.parse


def endpoint(url):
    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme != "http" or not parsed.hostname or parsed.username or parsed.password or parsed.fragment:
        raise ValueError("Use a plain HTTP file URL without embedded credentials")
    if not parsed.path.endswith("/files") or not urllib.parse.parse_qs(parsed.query).get("path"):
        raise ValueError("Expected /devices/<id>/files?path=<absolute-path>")
    return http.client.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=60), urllib.parse.urlunsplit(("", "", parsed.path, parsed.query, ""))


def copy_file(source_url, destination_url, source_key, destination_key):
    if not source_key or not destination_key:
        raise ValueError("Set LS_SOURCE_KEY and LS_DEST_KEY in the environment")
    source, source_path = endpoint(source_url)
    destination, destination_path = endpoint(destination_url)
    try:
        source.request("GET", source_path, headers={"Authorization": "Bearer " + source_key})
        response = source.getresponse()
        if response.status != 200:
            raise RuntimeError(f"Source refused the download: HTTP {response.status}")
        size = int(response.getheader("Content-Length", "-1"))
        if size < 0:
            raise RuntimeError("Source did not provide its file size")
        destination.putrequest("PUT", destination_path)
        destination.putheader("Authorization", "Bearer " + destination_key)
        destination.putheader("Content-Type", "application/octet-stream")
        destination.putheader("Content-Length", str(size))
        destination.endheaders()
        transferred = 0
        while transferred < size:
            block = response.read(min(256 * 1024, size - transferred))
            if not block:
                raise RuntimeError("Source disconnected before the complete file was received")
            destination.send(block)
            transferred += len(block)
        result = destination.getresponse()
        if result.status != 201:
            raise RuntimeError(f"Destination did not confirm completion: HTTP {result.status}")
        summary = json.loads(result.read(65536))
        if summary.get("ok") is not True or summary.get("bytes") != size:
            raise RuntimeError("Destination file size was not confirmed")
        return transferred
    finally:
        source.close()
        destination.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Stream a file between two device file URLs without Base64 or local storage.")
    parser.add_argument("source")
    parser.add_argument("destination")
    args = parser.parse_args()
    try:
        size = copy_file(args.source, args.destination, os.getenv("LS_SOURCE_KEY", ""), os.getenv("LS_DEST_KEY", ""))
        print(f"Transferred {size} bytes; destination confirmed completion.")
    except (ValueError, RuntimeError, OSError, http.client.HTTPException) as error:
        parser.exit(1, f"Transfer failed: {error}\n")
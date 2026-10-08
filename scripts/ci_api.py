"""Small HTTPS JSON client shared by the two CI services (no dependencies)."""
from __future__ import annotations

import json
import time
from urllib.error import HTTPError, URLError
from urllib.request import HTTPRedirectHandler, Request, build_opener

REPOSITORY = "TechDudie/problox"
TERMINAL = {"finished", "failed", "canceled", "timeout", "skipped"}


class NoApiRedirects(HTTPRedirectHandler):
    def redirect_request(self, _request, _response, _code, _message, _headers, _url):
        # Credentials belong only to the explicit service endpoint. In
        # particular, never turn a build POST into a redirected GET.
        return None


urlopen = build_opener(NoApiRedirects()).open


class ApiError(RuntimeError):
    def __init__(self, service: str, status: int = 0):
        self.status = status
        # API bodies can echo secrets supplied in a request. Never log them.
        super().__init__(f"{service} API returned HTTP {status}" if status else
                         f"{service} API could not be reached")


class JsonApi:
    def __init__(self, base: str, service: str, headers: dict | None = None):
        self.base = base.rstrip("/")
        self.service = service
        self.headers = {"Accept": "application/json", "User-Agent": "problox-ci"}
        self.headers.update(headers or {})

    def request(self, method: str, path: str, payload=None, *, retry=False, deadline=None):
        """Retry reads / explicitly idempotent operations, never build creation."""
        deadline = deadline if deadline is not None else time.monotonic() + 90
        body = json.dumps(payload).encode() if payload is not None else None
        headers = dict(self.headers)
        if body is not None:
            headers["Content-Type"] = "application/json"
        for attempt in range(5):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"{self.service} API deadline expired")
            delay = 2 ** attempt
            try:
                request = Request(self.base + path, body, headers, method=method)
                with urlopen(request, timeout=min(20, remaining)) as response:
                    data = response.read()
                    status = getattr(response, "status", 200)
                    content_type = getattr(response, "headers", {}).get("Content-Type", "unknown").split(";")[0]
                try:
                    return json.loads(data) if data else {}
                except (ValueError, UnicodeError) as exc:
                    raise RuntimeError(f"{self.service} API {method} {path} returned invalid JSON "
                                       f"(HTTP {status}, {content_type})") from exc
            except HTTPError as exc:
                error = ApiError(self.service, exc.code)
                transient = exc.code == 429 or 500 <= exc.code < 600
                if exc.code == 429:
                    try:
                        delay = max(delay, float(exc.headers.get("Retry-After") or
                                                exc.headers.get("ratelimit-reset") or delay))
                    except ValueError:
                        pass
                exc.close()
            except (URLError, TimeoutError, OSError):
                error, transient = ApiError(self.service), True
            if not retry or not transient or attempt == 4:
                raise error
            if time.monotonic() + delay >= deadline:
                raise TimeoutError(f"{self.service} API retry exceeds deadline")
            time.sleep(delay)
        raise AssertionError("unreachable")


class GitHub(JsonApi):
    def __init__(self, token: str = ""):
        headers = {"Accept": "application/vnd.github+json", "X-GitHub-Api-Version": "2026-03-10"}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        super().__init__("https://api.github.com", "GitHub", headers)

    def paginated(self, path, key, *, deadline=None):
        result = []
        separator = "&" if "?" in path else "?"
        for page in range(1, 101):
            data = self.request("GET", f"{path}{separator}per_page=100&page={page}",
                                retry=True, deadline=deadline)[key]
            result.extend(data)
            if len(data) < 100:
                return result
        raise RuntimeError("GitHub pagination limit exceeded")


class Codemagic(JsonApi):
    def __init__(self, token: str):
        headers = {"x-auth-token": token}
        super().__init__("https://codemagic.io/api/v3", "Codemagic", headers)
        self.legacy = JsonApi("https://api.codemagic.io", "Codemagic", headers)

    def build(self, build_id, *, deadline=None):
        return self.request("GET", f"/builds/{build_id}", retry=True, deadline=deadline)["data"]

    def actions(self, build_id, *, deadline=None):
        actions = []
        for page in range(1, 101):
            response = self.request("GET", f"/builds/{build_id}/actions?page_size=100&page={page}",
                                    retry=True, deadline=deadline)
            actions.extend(response["data"])
            if page >= response["total_pages"]:
                return actions
        raise RuntimeError("Codemagic pagination limit exceeded")

    def cancel(self, build_id):
        # The current v3 schema has no cancel endpoint; this documented endpoint
        # is idempotent and returns 208 when a build has already finished.
        try:
            self.legacy.request("POST", f"/builds/{build_id}/cancel", retry=True,
                                deadline=time.monotonic() + 30)
        except ApiError as exc:
            if exc.status != 404:
                raise

"""Minimal Home Assistant REST client."""

from __future__ import annotations

import json
import urllib.request

FEATURE_VOLUME_SET = 4
FEATURE_VOLUME_MUTE = 8


class HomeAssistant:
    def __init__(self, url: str, token: str, timeout: float = 15.0):
        self.url = url.rstrip("/")
        self.token = token
        self.timeout = timeout

    def _request(self, method: str, path: str, body: dict | None = None):
        req = urllib.request.Request(
            self.url + path,
            method=method,
            data=json.dumps(body).encode() if body is not None else None,
            headers={"Authorization": f"Bearer {self.token}", "Content-Type": "application/json"},
        )
        with urllib.request.urlopen(req, timeout=self.timeout) as resp:
            return json.loads(resp.read() or b"null")

    def state(self, entity_id: str) -> dict:
        return self._request("GET", f"/api/states/{entity_id}")

    def call(self, domain: str, service: str, **data):
        return self._request("POST", f"/api/services/{domain}/{service}", data)


class Silencer:
    """Silences a media player via mute, or via volume 0 if it cannot mute,
    and restores its original state afterwards."""

    def __init__(self, ha: HomeAssistant, entity_id: str):
        self.ha = ha
        self.entity_id = entity_id
        st = ha.state(entity_id)
        attrs = st.get("attributes", {})
        features = attrs.get("supported_features", 0)
        self.use_mute = bool(features & FEATURE_VOLUME_MUTE)
        if not self.use_mute and not features & FEATURE_VOLUME_SET:
            raise RuntimeError(f"{entity_id} supports neither mute nor volume_set")
        self.was_muted = bool(attrs.get("is_volume_muted", False))
        self.volume = attrs.get("volume_level")

    def set(self, silent: bool) -> None:
        if self.use_mute:
            self.ha.call("media_player", "volume_mute", entity_id=self.entity_id, is_volume_muted=silent)
        else:
            level = 0.0 if silent else (self.volume if self.volume is not None else 0.3)
            self.ha.call("media_player", "volume_set", entity_id=self.entity_id, volume_level=level)

    def restore(self) -> None:
        if self.use_mute:
            self.ha.call("media_player", "volume_mute", entity_id=self.entity_id, is_volume_muted=self.was_muted)
        elif self.volume is not None:
            self.ha.call("media_player", "volume_set", entity_id=self.entity_id, volume_level=self.volume)

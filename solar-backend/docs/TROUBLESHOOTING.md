# Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Log: "cannot reach broker" | `MQTT_HOST` is not the current EC2 public IP, or the security group does not allow TCP 1883 from your IP |
| Log: CONNACK refused 134/135 | wrong MQTT username/password (not retried); fix `.env` |
| Health `mqtt_subscriptions: denied` | EMQX authorization denies the `backend` user subscribing to that topic |
| Backend keeps disconnecting | two processes use the same `MQTT_CLIENT_ID` (e.g. PC and Docker at once) |
| POST returns 403 | `COMMAND_PUBLISH_ENABLED=false` (intended safety interlock) |
| POST 202 but PUBACK reason 16 "No matching subscribers" | nobody is subscribed to `/cmd`: device offline/not subscribed (clean session: command lost) |
| PUBACK 0x87 / POST 502 | EMQX does not allow the backend user to publish to `/cmd` |
| Command stays `PUBLISHED`, no ACK | device offline, or it **silently rejected** the command (expired, wrong fields, clock). Check ESP32 serial log |
| Expired command with no response | label `no_device_response_by_expiry`; silence cannot tell rejection from loss |
| Dashboard "Login is not enabled" | set `DASHBOARD_PASSWORD` in `.env` and restart |
| Dashboard login loops / 401 | cookie blocked, or `COOKIE_SECURE=true` over plain HTTP |
| Actual state shows "?" | no `/state` yet; wait up to 30 s after device connect |
| Actual state "last known (retained)" | only a retained state seen; may be old |
| ON/OFF buttons greyed | publishing disabled or backend not connected to MQTT (see banner) |
| `e2e_check` aborts: broker refused simulator | give the simulator user (`SIM_MQTT_USERNAME/PASSWORD`) publish rights on `solar/v1/testdev001/#` |
| Wrong times | backend host clock is wrong; `issued_at`/`expires_at` derive from it |
| Dashboard shows ONLINE but device unreachable / "ONLINE? no heartbeat" | broker status lags a dead link by up to ~90 s; heartbeat (every ~30 s) is the better signal. A command sent now may be delivered after the device reconnects if still unexpired (persistent session) |

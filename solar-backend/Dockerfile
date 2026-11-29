FROM python:3.12-slim
ENV PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1
WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY app ./app
COPY tools ./tools
# Run as a non-root user; /app/data holds the SQLite database (mount a volume here).
RUN useradd --create-home --uid 10001 solar && mkdir -p /app/data && chown -R solar /app/data
USER solar
EXPOSE 8000
HEALTHCHECK --interval=30s --timeout=5s --start-period=15s \
  CMD python -c "import urllib.request,sys; sys.exit(0 if urllib.request.urlopen('http://127.0.0.1:8000/api/health',timeout=4).status==200 else 1)"
# SINGLE worker on purpose: one MQTT client ID may only be connected once.
# --proxy-headers: behind Caddy, use the real client IP (login throttle). Port 8000 is only
# reachable from the Compose network and from localhost on the host, never from the internet.
CMD ["uvicorn", "app.main:app", "--host", "0.0.0.0", "--port", "8000", "--proxy-headers", "--forwarded-allow-ips", "*"]

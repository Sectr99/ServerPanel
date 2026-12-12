FROM python:3.12-slim
WORKDIR /app
COPY hub.py hub.example.toml ./
ENV PYTHONUNBUFFERED=1
EXPOSE 8787
# hub.toml (settings and credentials) and hub.db (history) live here: map it to appdata
VOLUME /config
HEALTHCHECK --interval=60s --timeout=5s CMD python -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8787/api/v1/health', timeout=4)"
CMD ["python", "hub.py", "--config", "/config/hub.toml"]

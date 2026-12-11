# 鱼排速冻试冻台 —— 多阶段构建
#   builder : 用 g++ 编译 C++17 求解核心（共享库 + CLI + 测试），并在构建期跑测试
#   runtime : python:3.11-slim 仅运行零三方依赖的标准库 Web 后端，ctypes 加载 .so

FROM gcc:12-bookworm AS builder
WORKDIR /src
COPY core/ ./core/
WORKDIR /src/core
RUN g++ -std=c++17 -O3 -Wall -Wextra -fPIC -shared -static-libgcc -static-libstdc++ -o libfreeze_core.so freeze_core.cpp \
    && g++ -std=c++17 -O3 -Wall -Wextra -static-libgcc -static-libstdc++ -o freeze-cli cli.cpp freeze_core.cpp \
    && g++ -std=c++17 -O2 -Wall -Wextra -o freeze-test test_core.cpp freeze_core.cpp \
    && ./freeze-test

FROM python:3.11-slim AS runtime
ENV PYTHONUNBUFFERED=1 \
    PYTHONDONTWRITEBYTECODE=1 \
    FREEZE_CORE_LIB=/app/libfreeze_core.so \
    FREEZE_WEB_DIR=/app/web \
    FREEZE_DATA_DIR=/data \
    PORT=8080 \
    HOST=0.0.0.0
WORKDIR /app
COPY --from=builder /src/core/libfreeze_core.so /app/libfreeze_core.so
COPY --from=builder /src/core/freeze-cli        /app/freeze-cli
COPY server/ ./server/
COPY web/ ./web/
RUN mkdir -p /data && chmod 0777 /data
VOLUME ["/data"]
EXPOSE 8080
HEALTHCHECK --interval=10s --timeout=5s --start-period=3s --retries=5 \
  CMD python3 -I -c "import urllib.request,sys; sys.exit(0 if urllib.request.urlopen('http://127.0.0.1:8080/api/health', timeout=4).status==200 else 1)"
CMD ["python3", "-I", "/app/server/server.py"]

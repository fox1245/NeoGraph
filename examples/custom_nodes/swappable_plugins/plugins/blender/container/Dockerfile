FROM ubuntu:24.04@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends blender \
    && rm -rf /var/lib/apt/lists/*
ENV HOME=/tmp OMP_NUM_THREADS=2
WORKDIR /workspace
USER 65532:65532
ENTRYPOINT ["blender","--background","--factory-startup","--disable-autoexec","-t","2","--python-exit-code","1","--python","/workspace/scene.py"]

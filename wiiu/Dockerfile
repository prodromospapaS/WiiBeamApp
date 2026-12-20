FROM ghcr.io/wiiu-env/devkitppc:20260225
RUN git clone https://github.com/wiiu-env/libmocha /libmocha && cd /libmocha && git checkout 50fefdf8307a875c63bdbdcf6c973779d4ddac92 && make -j4 && make install
WORKDIR /project

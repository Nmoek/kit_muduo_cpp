# Runtime base must match the Linux ABI used by prepare_image.py/build.
ARG KIT_RUNTIME_BASE
FROM ${KIT_RUNTIME_BASE}
COPY --chown=10001:10001 image-root/ /
ENV LD_LIBRARY_PATH=/opt/kit/lib
USER 10001:10001
WORKDIR /opt/kit
EXPOSE 5555
STOPSIGNAL SIGTERM
ENTRYPOINT ["/opt/kit/bin/kit_protocol_test_platform"]

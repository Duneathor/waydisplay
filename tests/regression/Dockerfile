FROM archlinux:base-devel
ARG JOBS=4
# BuildKit mounts the filtered checkout read-only. Keep package downloads
# and intermediate files out of separate image layers.
RUN --mount=type=bind,target=/source bash /source/tests/regression/build.sh
USER builder
ENV PYTHONDONTWRITEBYTECODE=1
ENTRYPOINT ["bash", "/work/tests/regression/entrypoint.sh"]

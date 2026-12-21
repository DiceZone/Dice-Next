FROM python:3.13-slim
WORKDIR /app
COPY server.py admin.html ./
RUN mkdir /data && chown 65534:65534 /data
USER 65534:65534
ENV FEEDBACK_HOST=0.0.0.0 FEEDBACK_DB=/data/feedback.db
VOLUME ["/data"]
EXPOSE 8096
CMD ["python","-B","server.py"]

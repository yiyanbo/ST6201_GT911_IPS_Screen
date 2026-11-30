FROM python:3.11-alpine
WORKDIR /srv
COPY dist/ dist/
COPY server.py server.py
ENV PORT=80
EXPOSE 80
CMD ["python", "server.py"]

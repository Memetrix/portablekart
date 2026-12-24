# docker build -t pknode server && docker run -d --restart=always -p 31415:31415/udp -v pknode:/data pknode
FROM python:3.12-alpine
COPY pknode.py /opt/pknode/pknode.py
VOLUME /data
EXPOSE 31415/udp
CMD ["python3", "/opt/pknode/pknode.py", "--port", "31415", "--db", "/data/pknode.sqlite"]

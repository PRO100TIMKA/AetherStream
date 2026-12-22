FROM node:22-alpine
WORKDIR /app
COPY package.json server.js ./
EXPOSE 8080/tcp
EXPOSE 3479/udp
CMD ["node", "server.js"]

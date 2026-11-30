# What check.sh runs in on another machine (REMOTE): a Java runtime and the tla2tools.jar check.sh brings along
FROM eclipse-temurin:25-jre
LABEL nano-tla=1
COPY tla2tools.jar /opt/tla/tla2tools.jar
ENV TLA2TOOLS=/opt/tla/tla2tools.jar
WORKDIR /work

PROG = news_rdd
SRCS = news_rdd.c

${PROG}: ${SRCS}

clean:
	-rm -f *.o ${PROG}

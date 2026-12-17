#include <mqueue.h>
#include <errno.h>

#define EMSGLOBALS 1
#include "ems.h"
#include "defines.h"

mqd_t tx_queue;
mqd_t rx_queue;

int setup_queue(mqd_t *queue, char *name) {
    struct mq_attr queue_attr;
    int error = 0;
    
    queue_attr.mq_maxmsg = 32;
    queue_attr.mq_msgsize = MAX_PACKET_SIZE;
    *queue = mq_open(name,
		     O_RDWR | O_NONBLOCK | O_CREAT,
		     0666, &queue_attr);
    if (*queue == (mqd_t)-1)
	return errno;
    else
	return 0;
}

void close_queues(ems *emsPtrL) {
    mq_close(rx_queue);
    mq_close(tx_queue);
    // dont unlink them, so a restarted daemon can reuse them,
    // and the decode daemon gets nothing from the old "zombie"-queue
}

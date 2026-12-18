void rx_packet(int *abort);
void rx_done();
void rx_resynchronize(void);

extern enum STATE state;
extern uint8_t read_expected[6];
extern struct timeval got_bus;
int rx_wait();
int rx_break();

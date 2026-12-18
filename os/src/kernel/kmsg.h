#ifndef KMSG_H
#define KMSG_H

void kmsg_putchar(char c);
void kmsg_dump(void);
void kmsg_replay(void (*put)(char));

#endif

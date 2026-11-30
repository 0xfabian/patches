#ifndef GUEST_THREAD_H
#define GUEST_THREAD_H

/* Private guest TEB/TLS state for a host thread executing guest code. */
struct guest_thread_environment {
    void *teb;
    void **tls_vector;
    void *tls_data;
    void **tls_expansion_slots;
};

void guest_thread_environment_destroy(struct guest_thread_environment *environment);
int guest_thread_environment_initialize(struct guest_thread_environment *environment);
int guest_thread_environment_enter(struct guest_thread_environment *environment, unsigned long *previous_gs);
void guest_thread_environment_leave(unsigned long previous_gs);

#endif

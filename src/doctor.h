#ifndef FASTFACE_DOCTOR_H
#define FASTFACE_DOCTOR_H

/* `fastface doctor`: check cameras, TPM, SELinux, services and PAM, and print what to do about
 * each problem. Changes nothing. The infrared camera is only turned on with `capture`.
 * Returns 0, or 1 if something is broken. */
int ff_doctor(int capture);

#endif /* FASTFACE_DOCTOR_H */

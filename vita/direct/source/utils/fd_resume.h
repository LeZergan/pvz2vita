#ifndef PVZ2_FD_RESUME_H
#define PVZ2_FD_RESUME_H

/* Read-only files whose handles stop working (standby without FdFix) are
 * reopened at the same position; see fd_resume.c. */
unsigned pvz2_fd_resume_reopened(void);
unsigned pvz2_fd_resume_failed(void);

#endif

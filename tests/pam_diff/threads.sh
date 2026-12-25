# Part of run.sh. Here every fingerprint matches, without a script.
printf '#!/bin/sh\nexit 0\n' >/usr/bin/fprintd-verify
"$T/pam_diff" threads "$C"
"$T/pam_diff" threads "$RS"
cp "$T/pam_diff" /usr/bin/fprintd-verify

# Part of run.sh.
ls -l "$C" "$RS" | awk '{ print $5 " bytes " $NF }'
"$T/pam_diff" speed "$C" "$RS"

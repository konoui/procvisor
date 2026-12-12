#!/bin/bash
# Run one test (tests/<name>.sh) on a throwaway EC2 instance and always
# terminate it. No SSH key or security group is created; the default VPC and
# security group are used, and results are read from the serial console.
#
#   AWS_PROFILE=prod scripts/ec2/oneshot.sh m1
#
# Termination layers (each works without the ones above it):
#   1. trap EXIT/INT/TERM here terminates the instance and waits for it.
#   2. Console stalled for PV_STALL_MINUTES (hard hang): send an NMI to get a
#      backtrace on the console, then terminate (via layer 1).
#   3. Inside the instance, oops/soft/hard lockup/hung task/NMI -> panic ->
#      reboot after 5s -> pv-after-crash.service prints the previous boot's log
#      and powers off; shutdown behaviour "terminate" ends the instance.
#   4. A CloudWatch alarm on StatusCheckFailed_Instance terminates the instance
#      if the kernel stops answering, even when this Mac is gone.
#   5. A userspace timer powers off after PV_MAX_MINUTES (only if the kernel lives).
#   Root volume is gp3 8 GiB, DeleteOnTermination. scripts/ec2/sweep.sh cleans up
#   anything left over.
#
# Env: PV_DRY_RUN=1 (only build the user data), PV_REGION (profile region),
#      PV_TYPE (c7i-flex.large), PV_MAX_MINUTES (40), PV_STALL_MINUTES (6)
set -euo pipefail

TEST=${1:?usage: oneshot.sh <test name, e.g. m1>}
REGION=${PV_REGION:-$(aws configure get region || true)}
REGION=${REGION:-ap-northeast-1}
TYPE=${PV_TYPE:-c7i-flex.large}
MAX_MIN=${PV_MAX_MINUTES:-40}
STALL_MIN=${PV_STALL_MINUTES:-6}
TAG=procvisor-oneshot
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=$(mktemp -d)
IID=""
ALARM=""

[ -f "$ROOT/tests/$TEST.sh" ] || { echo "no tests/$TEST.sh"; exit 2; }

cleanup() {
	local rc=$?
	trap - EXIT INT TERM
	if [ -n "$IID" ]; then
		echo ">> terminating $IID"
		aws ec2 terminate-instances --region "$REGION" --instance-ids "$IID" >/dev/null || true
		aws ec2 wait instance-terminated --region "$REGION" --instance-ids "$IID" || true
		echo ">> state: $(aws ec2 describe-instances --region "$REGION" --instance-ids "$IID" \
			--query 'Reservations[0].Instances[0].State.Name' --output text)"
		echo ">> leftover $TAG volumes: $(aws ec2 describe-volumes --region "$REGION" \
			--filters "Name=tag:Name,Values=$TAG" --query 'length(Volumes[])' --output text)"
	fi
	if [ -n "$ALARM" ]; then
		aws cloudwatch delete-alarms --region "$REGION" --alarm-names "$ALARM" || true
		echo ">> alarm $ALARM deleted"
	fi
	rm -rf "$WORK"
	exit $rc
}
trap cleanup EXIT INT TERM

console() {
	aws ec2 get-console-output --region "$REGION" --instance-id "$IID" --latest \
		--query Output --output text 2>/dev/null || true
}

state() {
	aws ec2 describe-instances --region "$REGION" --instance-ids "$IID" \
		--query 'Reservations[0].Instances[0].State.Name' --output text 2>/dev/null || echo unknown
}

# Sources travel inside the user data as plain-text heredocs; the whole user
# data is gzipped (cloud-init decompresses it) to stay under the 16 KiB limit.
SRC_FILES=$(cd "$ROOT" && ls kmod/Makefile kmod/*.c kmod/*.h kmod/*.S tools/Makefile tools/*.c "tests/$TEST.sh" 2>/dev/null)
emit_sources() {
	local f n=0
	for f in $SRC_FILES; do
		n=$((n + 1))
		printf "mkdir -p '%s'\ncat > '%s' <<'PV_EOF_%d'\n" "$(dirname "$f")" "$f" "$n"
		cat "$ROOT/$f"
		printf 'PV_EOF_%d\n' "$n"
	done
}

{
	cat <<PV_HDR
#!/bin/bash
shutdown -h +$MAX_MIN "procvisor: safety shutdown"
# cloud-init already copies this script's output to the serial console.
exec 2>&1
echo PV_STAGE_START

# Turn every kind of hang into panic -> reboot, and print all kernel messages
# on the serial console as they happen (dmesg is unreadable after a hang).
for kv in kernel.panic=5 kernel.panic_on_oops=1 kernel.softlockup_panic=1 \\
	kernel.hardlockup_panic=1 kernel.hung_task_panic=1 kernel.hung_task_timeout_secs=60 \\
	kernel.unknown_nmi_panic=1 kernel.panic_on_rcu_stall=1 kernel.softlockup_all_cpu_backtrace=1; do
	sysctl -w "\$kv" || true
done
dmesg -n 8

# After a panic reboot user data does not run again: report and power off.
mkdir -p /var/lib/pv
cat > /usr/local/sbin/pv-after-crash <<'PV_EOF_CRASH'
#!/bin/bash
if [ -e /var/lib/pv/started ] && [ ! -e /var/lib/pv/finished ]; then
	{
		echo PV_STAGE_FAIL_CRASH
		journalctl -k -b -1 --no-pager | tail -n 120
	} > /dev/ttyS0 2>&1
	systemctl poweroff
fi
PV_EOF_CRASH
chmod +x /usr/local/sbin/pv-after-crash
cat > /etc/systemd/system/pv-after-crash.service <<'PV_EOF_UNIT'
[Unit]
Description=procvisor: report a crashed test run and power off
After=systemd-journald.service

[Service]
Type=oneshot
ExecStart=/usr/local/sbin/pv-after-crash

[Install]
WantedBy=multi-user.target
PV_EOF_UNIT
systemctl enable pv-after-crash.service

modprobe -r kvm_intel kvm || true
export DEBIAN_FRONTEND=noninteractive
# Keep apt noise off the console: get-console-output only returns the last 64 KiB.
if ! { apt-get -o DPkg::Lock::Timeout=300 update -q && \\
	apt-get -o DPkg::Lock::Timeout=300 install -y -q build-essential "linux-headers-\$(uname -r)"; } \\
	> /var/log/pv-apt.log 2>&1; then
	tail -n 30 /var/log/pv-apt.log; echo PV_STAGE_FAIL_APT; touch /var/lib/pv/finished; exit 1
fi
echo PV_STAGE_APT_OK
mkdir -p /root/pv && cd /root/pv
PV_HDR
	emit_sources
	cat <<PV_TAIL
echo "PV_KERNEL \$(uname -r)"
dmesg -C
touch /var/lib/pv/started
sync
if bash tests/$TEST.sh; then echo PV_STAGE_DONE; else echo PV_STAGE_FAIL_TEST; dmesg | tail -n 40; fi
touch /var/lib/pv/finished
PV_TAIL
} > "$WORK/user-data.sh"

gzip -9 -n -c "$WORK/user-data.sh" > "$WORK/user-data.gz"
SIZE=$(wc -c < "$WORK/user-data.gz" | tr -d ' ')
[ "$SIZE" -lt 16000 ] || { echo "user data too large even gzipped: $SIZE bytes (move sources to S3)"; exit 2; }
if [ "${PV_DRY_RUN:-0}" = 1 ]; then
	cp "$WORK/user-data.sh" "${PV_DRY_RUN_OUT:-./user-data.dry-run.sh}"
	echo ">> dry run: user data (${SIZE}B) written, nothing launched"
	exit 0
fi

AMI=$(aws ssm get-parameter --region "$REGION" \
	--name /aws/service/canonical/ubuntu/server/24.04/stable/current/amd64/hvm/ebs-gp3/ami-id \
	--query Parameter.Value --output text)

echo ">> launching $TYPE in $REGION for tests/$TEST.sh (user data ${SIZE}B gzipped, self-shutdown ${MAX_MIN}m)"
IID=$(aws ec2 run-instances --region "$REGION" \
	--image-id "$AMI" --instance-type "$TYPE" \
	--cpu-options "NestedVirtualization=enabled" \
	--instance-initiated-shutdown-behavior terminate \
	--block-device-mappings '[{"DeviceName":"/dev/sda1","Ebs":{"VolumeSize":8,"VolumeType":"gp3","DeleteOnTermination":true}}]' \
	--user-data "fileb://$WORK/user-data.gz" \
	--tag-specifications "ResourceType=instance,Tags=[{Key=Name,Value=$TAG}]" \
		"ResourceType=volume,Tags=[{Key=Name,Value=$TAG}]" \
	--query 'Instances[0].InstanceId' --output text)
echo ">> instance $IID"

# Layer 4: terminate from AWS's side if the kernel stops answering.
ALARM="$TAG-$IID"
aws cloudwatch put-metric-alarm --region "$REGION" --alarm-name "$ALARM" \
	--namespace AWS/EC2 --metric-name StatusCheckFailed_Instance \
	--dimensions "Name=InstanceId,Value=$IID" --statistic Maximum \
	--period 60 --evaluation-periods 5 --threshold 1 \
	--comparison-operator GreaterThanOrEqualToThreshold \
	--treat-missing-data notBreaching \
	--alarm-actions "arn:aws:automate:$REGION:ec2:terminate"
echo ">> alarm $ALARM: terminate after 5 min of failed instance status checks"

aws ec2 wait instance-running --region "$REGION" --instance-ids "$IID"
echo ">> running; polling serial console"

deadline=$(( $(date +%s) + MAX_MIN * 60 ))
last_hash="" last_change=$(date +%s) out="" hung=0
while [ "$(date +%s)" -lt "$deadline" ]; do
	sleep 30
	new=$(console)
	[ -n "$new" ] && out=$new
	if grep -q -e PV_STAGE_DONE -e PV_STAGE_FAIL <<<"$out"; then
		break
	fi
	st=$(state)
	case "$st" in
	shutting-down|terminated|stopping|stopped)
		echo ">> instance is $st"
		break ;;
	esac
	hash=$(printf '%s' "$out" | shasum | cut -d' ' -f1)
	if [ "$hash" != "$last_hash" ]; then
		last_hash=$hash
		last_change=$(date +%s)
	elif [ $(( $(date +%s) - last_change )) -ge $(( STALL_MIN * 60 )) ]; then
		hung=1
		break
	fi
	echo "   ... $(grep -o -e 'PV_STAGE_[A-Z_]*' -e 'PV_STEP [a-z0-9-]*' <<<"$out" | tail -n 1 || true)"
done

if [ "$hung" = 1 ]; then
	# Layer 2: ask for an NMI; with unknown_nmi_panic=1 a live-but-stuck kernel
	# panics and prints backtraces on the console before we terminate.
	echo ">> console unchanged for ${STALL_MIN}m: sending diagnostic NMI"
	aws ec2 send-diagnostic-interrupt --region "$REGION" --instance-id "$IID" || true
	sleep 60
	new=$(console)
	[ -n "$new" ] && out=$new
fi

LOG="$ROOT/.logs/$TEST-$IID.console.log"
mkdir -p "$ROOT/.logs" && printf '%s\n' "$out" > "$LOG"
echo "================ console (procvisor part) ================"
# PV_STAGE_START may have scrolled out of the 64 KiB console window.
if grep -q PV_STAGE_START <<<"$out"; then
	sed -n '/PV_STAGE_START/,$p' <<<"$out"
else
	printf '%s\n' "$out"
fi | grep -v -e '^<14>' -e 'SSH HOST KEY' -e '^ssh-' -e '^ecdsa-' | tail -n 150 || true
echo "=========================================================="
echo ">> full console saved to $LOG"
grep -q PV_STAGE_DONE <<<"$out"

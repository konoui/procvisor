#!/bin/bash
# Long-lived dev instance driven over SSH (EC2 Instance Connect, no key pair).
#
#   AWS_PROFILE=prod scripts/ec2/dev.sh up          # launch, wait until ready
#   AWS_PROFILE=prod scripts/ec2/dev.sh run m2      # sync sources, run tests/m2.sh
#   AWS_PROFILE=prod scripts/ec2/dev.sh down        # terminate and clean up
#
# Other commands: sync, ssh [cmd], console, nmi, reboot, wait, lastlog,
#                 status, extend MINUTES
#
# Billing guards (each works without the others):
#   1. "down" terminates the instance, deletes its security group and alarm.
#   2. In the instance, a systemd timer powers off at a hard deadline
#      (PV_TTL_MINUTES, default 120; "extend" moves it) and after
#      PV_IDLE_MINUTES (default 30) without an SSH connection. The instance
#      is launched with shutdown behaviour "terminate", so power off = gone.
#      Both survive reboots (state lives in /etc/pv).
#   3. A CloudWatch alarm terminates the instance after 5 minutes of failed
#      instance status checks (kernel hung, userspace timer cannot run).
#   4. scripts/ec2/sweep.sh --yes removes anything tagged procvisor-*.
#
# A panic reboots the instance after 5s (kernel.panic=5); "wait" then
# "lastlog" shows the previous boot's kernel log. "console" reads the serial
# console (works while hung); "nmi" asks a stuck kernel to panic with
# backtraces; "reboot" resets a hung instance.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DEV="$ROOT/.dev"
STATE="$DEV/state"
KEY="$DEV/key"
KH="$DEV/known_hosts"
TAG=procvisor-dev
TYPE=${PV_TYPE:-c7i-flex.large}
TTL_MIN=${PV_TTL_MINUTES:-120}
IDLE_MIN=${PV_IDLE_MINUTES:-30}
MAX_EXTEND_MIN=480

REGION=${PV_REGION:-$(aws configure get region || true)}
REGION=${REGION:-ap-northeast-1}
IID="" SG="" ALARM="" MYIP=""

log() { echo ">> $*" >&2; }

save_state() {
	mkdir -p "$DEV"
	printf 'REGION=%q\nIID=%q\nSG=%q\nALARM=%q\nMYIP=%q\n' \
		"$REGION" "$IID" "$SG" "$ALARM" "$MYIP" > "$STATE"
}

load_state() {
	[ -f "$STATE" ] || { log "no dev instance (run: dev.sh up)"; exit 1; }
	# shellcheck disable=SC1090
	. "$STATE"
}

inst_state() {
	aws ec2 describe-instances --region "$REGION" --instance-ids "$IID" \
		--query 'Reservations[0].Instances[0].State.Name' --output text 2>/dev/null || echo unknown
}

host() {
	aws ec2 describe-instances --region "$REGION" --instance-ids "$IID" \
		--query 'Reservations[0].Instances[0].PublicIpAddress' --output text
}

my_ip() { curl -fsS --max-time 10 https://checkip.amazonaws.com | tr -d '[:space:]'; }

# Follow this Mac's public IP: only it may reach port 22.
ensure_ingress() {
	local ip
	ip=$(my_ip)
	[ "$ip" = "$MYIP" ] && return 0
	aws ec2 authorize-security-group-ingress --region "$REGION" --group-id "$SG" \
		--protocol tcp --port 22 --cidr "$ip/32" >/dev/null
	if [ -n "$MYIP" ]; then
		aws ec2 revoke-security-group-ingress --region "$REGION" --group-id "$SG" \
			--protocol tcp --port 22 --cidr "$MYIP/32" >/dev/null || true
	fi
	MYIP=$ip
	save_state
	log "ssh allowed from $ip/32 only"
}

pv_ssh() {
	local h tty=()
	if [ "${1:-}" = -t ]; then tty=(-t); shift; fi
	h=$(host)
	[ "$h" != None ] || { log "instance has no public IP (state: $(inst_state))"; return 255; }
	# The pushed key is accepted for 60 seconds, enough to open the session.
	# The API now and then fails with "ServiceException"; nothing ran yet, so retry.
	local try
	for try in 1 2 3 4 5; do
		if aws ec2-instance-connect send-ssh-public-key --region "$REGION" \
			--instance-id "$IID" --instance-os-user ubuntu \
			--ssh-public-key "file://$KEY.pub" >/dev/null; then
			break
		fi
		[ "$try" -lt 5 ] || return 255
		sleep 3
	done
	# ${a[@]+...}: an empty array is "unbound" under set -u in macOS bash 3.2.
	ssh ${tty[@]+"${tty[@]}"} -i "$KEY" -o IdentitiesOnly=yes -o UserKnownHostsFile="$KH" \
		-o StrictHostKeyChecking=accept-new -o ConnectTimeout=10 \
		-o ServerAliveInterval=10 -o ServerAliveCountMax=6 -o LogLevel=ERROR \
		"ubuntu@$h" "$@"
}

user_data() {
	cat <<PV_UD
#!/bin/bash
echo PV_SETUP_START > /dev/ttyS0
mkdir -p /etc/pv /var/lib/pv
echo \$(( \$(date +%s) + $TTL_MIN * 60 )) > /etc/pv/deadline
echo $IDLE_MIN > /etc/pv/idle_minutes

# Billing guard: power off (= terminate) at the deadline or when idle.
cat > /usr/local/sbin/pv-watchdog <<'PV_EOF_WD'
#!/bin/bash
now=\$(date +%s)
dl=\$(cat /etc/pv/deadline 2>/dev/null || echo 0)
idle=\$(cat /etc/pv/idle_minutes 2>/dev/null || echo 30)
if [ "\$now" -ge "\$dl" ]; then
	echo "PV_WATCHDOG deadline reached: power off" > /dev/ttyS0
	systemctl poweroff; exit 0
fi
if ss -Htn state established '( sport = :22 )' | grep -q .; then
	touch /var/lib/pv/active
fi
last=\$(stat -c %Y /var/lib/pv/active 2>/dev/null || echo 0)
boot=\$(( now - \$(cut -d. -f1 /proc/uptime) ))
[ "\$last" -ge "\$boot" ] || last=\$boot     # a reboot starts a new idle window
if [ \$(( now - last )) -ge \$(( idle * 60 )) ]; then
	echo "PV_WATCHDOG idle for \${idle}m: power off" > /dev/ttyS0
	systemctl poweroff
fi
PV_EOF_WD
chmod +x /usr/local/sbin/pv-watchdog
cat > /etc/systemd/system/pv-watchdog.service <<'PV_EOF_SVC'
[Unit]
Description=procvisor billing guard
[Service]
Type=oneshot
ExecStart=/usr/local/sbin/pv-watchdog
PV_EOF_SVC
cat > /etc/systemd/system/pv-watchdog.timer <<'PV_EOF_TMR'
[Unit]
Description=procvisor billing guard
[Timer]
OnBootSec=60
OnUnitActiveSec=60
AccuracySec=10s
[Install]
WantedBy=timers.target
PV_EOF_TMR
systemctl daemon-reload
systemctl enable --now pv-watchdog.timer

# Every kind of hang becomes panic -> reboot after 5s; all kernel messages
# go to the serial console. Persisted so they survive the reboot.
cat > /etc/sysctl.d/90-procvisor.conf <<'PV_EOF_SYSCTL'
kernel.panic = 5
kernel.panic_on_oops = 1
kernel.softlockup_panic = 1
kernel.hardlockup_panic = 1
kernel.hung_task_panic = 1
kernel.hung_task_timeout_secs = 60
kernel.unknown_nmi_panic = 1
kernel.panic_on_rcu_stall = 1
kernel.softlockup_all_cpu_backtrace = 1
kernel.printk = 8 4 1 8
PV_EOF_SYSCTL
sysctl --system > /dev/null

# procvisor owns VMX (and is built as kvm-intel): keep the real KVM out.
printf 'blacklist kvm_intel\nblacklist kvm\n' > /etc/modprobe.d/procvisor.conf
modprobe -r kvm_intel kvm || true

# No surprise kernel upgrades (headers must match the running kernel).
systemctl disable --now unattended-upgrades.service apt-daily.timer apt-daily-upgrade.timer || true

export DEBIAN_FRONTEND=noninteractive
if { apt-get -o DPkg::Lock::Timeout=300 update -q && \\
	apt-get -o DPkg::Lock::Timeout=300 install -y -q build-essential ec2-instance-connect \\
		"linux-headers-\$(uname -r)"; } > /var/log/pv-apt.log 2>&1; then
	touch /var/lib/pv/setup-done
	echo PV_SETUP_DONE > /dev/ttyS0
else
	echo PV_SETUP_FAIL > /dev/ttyS0
	tail -n 30 /var/log/pv-apt.log > /dev/ttyS0
fi
PV_UD
}

# Runs as a child process so that "set -e" aborts it on the first failure;
# the caller cleans up with "down".
cmd__up() {
	local vpc ami ud h i
	mkdir -p "$DEV"
	[ -f "$KEY" ] || ssh-keygen -q -t ed25519 -N '' -C procvisor-dev -f "$KEY"
	rm -f "$KH"

	vpc=$(aws ec2 describe-vpcs --region "$REGION" --filters Name=isDefault,Values=true \
		--query 'Vpcs[0].VpcId' --output text)
	SG=$(aws ec2 create-security-group --region "$REGION" --vpc-id "$vpc" \
		--group-name "$TAG-$(date +%Y%m%d%H%M%S)" \
		--description "procvisor dev: ssh from one IP" \
		--tag-specifications "ResourceType=security-group,Tags=[{Key=Name,Value=$TAG}]" \
		--query GroupId --output text)
	save_state
	ensure_ingress

	ud=$(mktemp)
	user_data | gzip -9 -n > "$ud"
	ami=$(aws ssm get-parameter --region "$REGION" \
		--name /aws/service/canonical/ubuntu/server/24.04/stable/current/amd64/hvm/ebs-gp3/ami-id \
		--query Parameter.Value --output text)
	log "launching $TYPE in $REGION (deadline ${TTL_MIN}m, idle ${IDLE_MIN}m)"
	IID=$(aws ec2 run-instances --region "$REGION" \
		--image-id "$ami" --instance-type "$TYPE" \
		--cpu-options "NestedVirtualization=enabled" \
		--instance-initiated-shutdown-behavior terminate \
		--security-group-ids "$SG" \
		--block-device-mappings '[{"DeviceName":"/dev/sda1","Ebs":{"VolumeSize":8,"VolumeType":"gp3","DeleteOnTermination":true}}]' \
		--user-data "fileb://$ud" \
		--tag-specifications "ResourceType=instance,Tags=[{Key=Name,Value=$TAG}]" \
			"ResourceType=volume,Tags=[{Key=Name,Value=$TAG}]" \
		--query 'Instances[0].InstanceId' --output text)
	rm -f "$ud"
	save_state
	log "instance $IID"

	ALARM="$TAG-$IID"
	aws cloudwatch put-metric-alarm --region "$REGION" --alarm-name "$ALARM" \
		--namespace AWS/EC2 --metric-name StatusCheckFailed_Instance \
		--dimensions "Name=InstanceId,Value=$IID" --statistic Maximum \
		--period 60 --evaluation-periods 5 --threshold 1 \
		--comparison-operator GreaterThanOrEqualToThreshold \
		--treat-missing-data notBreaching \
		--alarm-actions "arn:aws:automate:$REGION:ec2:terminate"
	save_state
	log "alarm $ALARM: terminate after 5 min of failed status checks"

	aws ec2 wait instance-running --region "$REGION" --instance-ids "$IID"
	cmd_wait
	log "waiting for setup (apt, headers)"
	for i in $(seq 1 60); do
		if pv_ssh 'test -e /var/lib/pv/setup-done' 2>/dev/null; then
			h=$(host)
			log "ready: $IID at $h ($(pv_ssh uname -r))"
			return 0
		fi
		if aws ec2 get-console-output --region "$REGION" --instance-id "$IID" --latest \
			--query Output --output text 2>/dev/null | grep -q PV_SETUP_FAIL; then
			log "setup failed:"; cmd_console; return 1
		fi
		sleep 10
	done
	log "setup did not finish in 10 minutes"
	return 1
}

cmd_up() {
	local interrupted=0
	if [ -f "$STATE" ]; then
		load_state
		case "$(inst_state)" in
		pending|running) log "already up: $IID (dev.sh down first)"; return 0 ;;
		esac
		log "cleaning up the previous dev instance"
		cmd_down
	fi
	trap 'interrupted=1' INT
	if ! "$0" _up || [ "$interrupted" = 1 ]; then
		trap - INT
		log "up failed: cleaning up"
		[ -f "$STATE" ] && cmd_down
		return 1
	fi
	trap - INT
}

cmd_wait() {
	local i
	load_state
	ensure_ingress
	log "waiting for ssh"
	for i in $(seq 1 60); do
		if pv_ssh true 2>/dev/null; then return 0; fi
		sleep 5
	done
	log "ssh did not come up in 5 minutes (state: $(inst_state))"
	return 1
}

cmd_sync() {
	load_state
	ensure_ingress
	(cd "$ROOT" && COPYFILE_DISABLE=1 tar -czf - --exclude '*.o' --exclude '*.ko' \
		--exclude '*.mod' --exclude '*.mod.c' --exclude '.*.cmd' --exclude '*.order' \
		--exclude '*.symvers' --exclude 'tools/pvctl' kmod runtime tools demo tests) |
		pv_ssh 'sudo mkdir -p /root/pv && sudo tar -xzf - -C /root/pv --no-same-owner'
	log "synced kmod runtime tools demo tests -> /root/pv"
}

cmd_run() {
	local t=${1:?usage: dev.sh run <test>} logf rc
	[ -f "$ROOT/tests/$t.sh" ] || { log "no tests/$t.sh"; return 2; }
	cmd_sync
	mkdir -p "$ROOT/.logs"
	logf="$ROOT/.logs/dev-$t-$(date +%Y%m%d-%H%M%S).log"
	set +e
	pv_ssh "sudo bash -c 'cd /root/pv && dmesg -C && bash tests/$t.sh'" 2>&1 | tee "$logf"
	rc=${PIPESTATUS[0]}
	set -e
	log "log saved to $logf"
	if [ "$rc" = 255 ]; then
		log "ssh connection lost: the kernel probably hung or panicked"
		sleep 15
		cmd_console | tee -a "$logf"
		log "next: dev.sh nmi (stuck), dev.sh wait && dev.sh lastlog (after panic reboot), dev.sh reboot"
	fi
	return "$rc"
}

cmd_ssh() {
	load_state
	ensure_ingress
	if [ $# -eq 0 ]; then pv_ssh -t; else pv_ssh "$@"; fi
}

cmd_console() {
	local f
	load_state
	mkdir -p "$ROOT/.logs"
	f="$ROOT/.logs/console-$IID-$(date +%Y%m%d-%H%M%S).log"
	aws ec2 get-console-output --region "$REGION" --instance-id "$IID" --latest \
		--query Output --output text > "$f" || true
	grep -v -e '^<14>' -e 'SSH HOST KEY' -e '^ssh-' -e '^ecdsa-' "$f" | tail -n "${PV_CONSOLE_LINES:-120}" || true
	log "console saved to $f"
}

cmd_nmi() {
	load_state
	aws ec2 send-diagnostic-interrupt --region "$REGION" --instance-id "$IID"
	log "NMI sent; in ~30s: dev.sh console"
}

cmd_reboot() {
	load_state
	aws ec2 reboot-instances --region "$REGION" --instance-ids "$IID"
	log "reboot requested; then: dev.sh wait"
}

cmd_lastlog() {
	load_state
	ensure_ingress
	pv_ssh "sudo journalctl -k -b -1 --no-pager | tail -n ${PV_LASTLOG_LINES:-150}"
}

cmd_status() {
	load_state
	echo "instance $IID: $(inst_state), host $(host), sg $SG, alarm $ALARM, ssh from $MYIP"
	if [ "$(inst_state)" = running ]; then
		ensure_ingress
		pv_ssh 'dl=$(cat /etc/pv/deadline); echo "power off in $(( (dl - $(date +%s)) / 60 )) min (deadline), idle limit $(cat /etc/pv/idle_minutes) min"' || true
	fi
}

cmd_extend() {
	local m=${1:?usage: dev.sh extend <minutes from now>}
	[ "$m" -ge 1 ] && [ "$m" -le "$MAX_EXTEND_MIN" ] || { log "1..$MAX_EXTEND_MIN minutes"; return 2; }
	load_state
	ensure_ingress
	pv_ssh "echo \$(( \$(date +%s) + $m * 60 )) | sudo tee /etc/pv/deadline >/dev/null"
	log "deadline moved to $m minutes from now"
}

cmd_down() {
	local i
	load_state
	if [ -n "$IID" ]; then
		log "terminating $IID"
		aws ec2 terminate-instances --region "$REGION" --instance-ids "$IID" >/dev/null || true
		aws ec2 wait instance-terminated --region "$REGION" --instance-ids "$IID" || true
		log "state: $(inst_state)"
	fi
	if [ -n "$ALARM" ]; then
		aws cloudwatch delete-alarms --region "$REGION" --alarm-names "$ALARM" || true
		log "alarm $ALARM deleted"
	fi
	if [ -n "$SG" ]; then
		# The ENI may hold the group for a little while after termination.
		for i in $(seq 1 24); do
			if aws ec2 delete-security-group --region "$REGION" --group-id "$SG" >/dev/null 2>&1; then
				log "security group $SG deleted"; SG=""; break
			fi
			sleep 5
		done
		[ -z "$SG" ] || log "WARNING: could not delete $SG (sweep.sh --yes later)"
	fi
	rm -f "$STATE" "$KH"
	"$ROOT/scripts/ec2/sweep.sh"
}

cmd=${1:-}
shift || true
case "$cmd" in
_up) cmd__up ;;
up|down|wait|sync|run|ssh|console|nmi|reboot|lastlog|status|extend) "cmd_$cmd" "$@" ;;
*) sed -n '2,10p' "$0"; exit 2 ;;
esac

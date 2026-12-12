#!/bin/bash
# One-shot M0 probe on EC2: launch, build pv_probe via user data, read the
# report from the serial console, then terminate. No SSH key or security group
# is created; the default VPC/security group are used.
#
# Billing safety (three independent layers):
#   1. trap EXIT/INT/TERM here terminates the instance and waits for it.
#   2. The instance schedules its own shutdown after PV_MAX_MINUTES, and
#      instance-initiated shutdown behaviour is "terminate".
#   3. The root EBS volume is deleted on termination (AMI default).
#
# Env: AWS_PROFILE, PV_REGION (default: profile region), PV_TYPE (c7i-flex.large),
#      PV_MAX_MINUTES (40)
set -euo pipefail

REGION=${PV_REGION:-$(aws configure get region || true)}
REGION=${REGION:-ap-northeast-1}
TYPE=${PV_TYPE:-c7i-flex.large}
MAX_MIN=${PV_MAX_MINUTES:-40}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=$(mktemp -d)
IID=""

cleanup() {
	local rc=$?
	trap - EXIT INT TERM
	if [ -n "$IID" ]; then
		echo ">> terminating $IID"
		aws ec2 terminate-instances --region "$REGION" --instance-ids "$IID" >/dev/null || true
		aws ec2 wait instance-terminated --region "$REGION" --instance-ids "$IID" || true
		echo ">> state: $(aws ec2 describe-instances --region "$REGION" --instance-ids "$IID" \
			--query 'Reservations[0].Instances[0].State.Name' --output text)"
		echo ">> leftover procvisor volumes: $(aws ec2 describe-volumes --region "$REGION" \
			--filters Name=tag:Name,Values=procvisor-probe --query 'length(Volumes[])' --output text)"
	fi
	rm -rf "$WORK"
	exit $rc
}
trap cleanup EXIT INT TERM

# User data: everything the instance needs, sources embedded.
{
	cat <<EOF
#!/bin/bash
shutdown -h +$MAX_MIN "procvisor probe: safety shutdown"
exec > >(tee /dev/ttyS0) 2>&1
echo PV_STAGE_START
modprobe -r kvm_intel kvm || true
export DEBIAN_FRONTEND=noninteractive
apt-get update -q && apt-get install -y -q build-essential "linux-headers-\$(uname -r)" || { echo PV_STAGE_FAIL_APT; exit 1; }
mkdir -p /root/kmod
cat > /root/kmod/pv_probe.c <<'PV_EOF_SRC'
EOF
	cat "$ROOT/kmod/pv_probe.c"
	echo "PV_EOF_SRC"
	echo "cat > /root/kmod/Makefile <<'PV_EOF_MK'"
	cat "$ROOT/kmod/Makefile"
	echo "PV_EOF_MK"
	cat <<'EOF'
cd /root/kmod
uname -r
make 2>&1 || { echo PV_STAGE_FAIL_BUILD; exit 1; }
dmesg -C
insmod pv_probe.ko || { echo PV_STAGE_FAIL_INSMOD; dmesg | tail -n 30; exit 1; }
echo PV_REPORT_BEGIN
dmesg | grep pv_probe
echo PV_REPORT_END
rmmod pv_probe
echo PV_STAGE_DONE
EOF
} > "$WORK/user-data.sh"

AMI=$(aws ssm get-parameter --region "$REGION" \
	--name /aws/service/canonical/ubuntu/server/24.04/stable/current/amd64/hvm/ebs-gp3/ami-id \
	--query Parameter.Value --output text)

echo ">> launching $TYPE in $REGION (ami $AMI), self-shutdown after ${MAX_MIN}m"
IID=$(aws ec2 run-instances --region "$REGION" \
	--image-id "$AMI" --instance-type "$TYPE" \
	--cpu-options "NestedVirtualization=enabled" \
	--instance-initiated-shutdown-behavior terminate \
	--block-device-mappings '[{"DeviceName":"/dev/sda1","Ebs":{"VolumeSize":8,"VolumeType":"gp3","DeleteOnTermination":true}}]' \
	--user-data "file://$WORK/user-data.sh" \
	--tag-specifications 'ResourceType=instance,Tags=[{Key=Name,Value=procvisor-probe}]' \
		'ResourceType=volume,Tags=[{Key=Name,Value=procvisor-probe}]' \
	--query 'Instances[0].InstanceId' --output text)
echo ">> instance $IID"

aws ec2 wait instance-running --region "$REGION" --instance-ids "$IID"
echo ">> running; polling serial console"

deadline=$(( $(date +%s) + MAX_MIN * 60 ))
out=""
while [ "$(date +%s)" -lt "$deadline" ]; do
	sleep 30
	out=$(aws ec2 get-console-output --region "$REGION" --instance-id "$IID" --latest \
		--query Output --output text 2>/dev/null || true)
	if grep -q -e PV_STAGE_DONE -e PV_STAGE_FAIL <<<"$out"; then
		break
	fi
	echo "   ... $(grep -o 'PV_STAGE_[A-Z_]*' <<<"$out" | tail -n 1 || echo waiting)"
done

echo "================ console (procvisor part) ================"
sed -n '/PV_STAGE_START/,$p' <<<"$out" | grep -v -e '^Get:' -e '^Selecting' -e '^Preparing' -e '^Unpacking' -e '^Setting up' | tail -n 80
echo "=========================================================="
grep -q PV_STAGE_DONE <<<"$out"

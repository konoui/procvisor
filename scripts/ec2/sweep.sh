#!/bin/bash
# Safety net: terminate every procvisor instance, delete its alarms and
# security groups.
#   AWS_PROFILE=prod scripts/ec2/sweep.sh        # list only
#   AWS_PROFILE=prod scripts/ec2/sweep.sh --yes  # terminate and delete
set -euo pipefail
REGION=${PV_REGION:-$(aws configure get region || true)}
REGION=${REGION:-ap-northeast-1}

ids=$(aws ec2 describe-instances --region "$REGION" \
	--filters "Name=tag:Name,Values=procvisor-*" \
		"Name=instance-state-name,Values=pending,running,stopping,stopped,shutting-down" \
	--query 'Reservations[].Instances[].InstanceId' --output text)
alarms=$(aws cloudwatch describe-alarms --region "$REGION" --alarm-name-prefix procvisor- \
	--query 'MetricAlarms[].AlarmName' --output text)
vols=$(aws ec2 describe-volumes --region "$REGION" --filters "Name=tag:Name,Values=procvisor-*" \
	--query 'Volumes[].[VolumeId,State]' --output text)

sgs=$(aws ec2 describe-security-groups --region "$REGION" \
	--filters "Name=tag:Name,Values=procvisor-*" --query 'SecurityGroups[].GroupId' --output text)

echo "instances: ${ids:-none}"
echo "alarms:    ${alarms:-none}"
echo "volumes:   ${vols:-none}"
echo "sgs:       ${sgs:-none}"

[ "${1:-}" = --yes ] || exit 0
if [ -n "$ids" ]; then
	aws ec2 terminate-instances --region "$REGION" --instance-ids $ids >/dev/null
	aws ec2 wait instance-terminated --region "$REGION" --instance-ids $ids
	echo "terminated: $ids"
fi
if [ -n "$alarms" ]; then
	aws cloudwatch delete-alarms --region "$REGION" --alarm-names $alarms
	echo "deleted alarms: $alarms"
fi
for sg in $sgs; do
	aws ec2 delete-security-group --region "$REGION" --group-id "$sg" >/dev/null &&
		echo "deleted security group: $sg" || echo "could not delete $sg (still in use?)"
done

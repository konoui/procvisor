#!/bin/bash
# Launch one procvisor dev instance with nested virtualization enabled.
#
# Required env: PV_KEY_NAME, PV_SG_ID, PV_SUBNET_ID
# Optional env: PV_REGION (us-east-1), PV_TYPE (c7i-flex.large), PV_SPOT=1
set -euo pipefail

: "${PV_KEY_NAME:?set PV_KEY_NAME}" "${PV_SG_ID:?set PV_SG_ID}" "${PV_SUBNET_ID:?set PV_SUBNET_ID}"
REGION=${PV_REGION:-us-east-1}
TYPE=${PV_TYPE:-c7i-flex.large}
DIR=$(cd "$(dirname "$0")" && pwd)

AMI=$(aws ssm get-parameter --region "$REGION" \
  --name /aws/service/canonical/ubuntu/server/24.04/stable/current/amd64/hvm/ebs-gp3/ami-id \
  --query Parameter.Value --output text)

MARKET=()
if [ "${PV_SPOT:-0}" = 1 ]; then
  MARKET=(--instance-market-options 'MarketType=spot,SpotOptions={SpotInstanceType=persistent,InstanceInterruptionBehavior=stop}')
fi

aws ec2 run-instances --region "$REGION" \
  --image-id "$AMI" --instance-type "$TYPE" \
  --block-device-mappings '[{"DeviceName":"/dev/sda1","Ebs":{"VolumeSize":8,"VolumeType":"gp3","DeleteOnTermination":true}}]' \
  --cpu-options "NestedVirtualization=enabled" \
  --key-name "$PV_KEY_NAME" --security-group-ids "$PV_SG_ID" --subnet-id "$PV_SUBNET_ID" \
  --user-data "file://$DIR/user-data.sh" \
  --tag-specifications 'ResourceType=instance,Tags=[{Key=Name,Value=procvisor-dev}]' \
  "${MARKET[@]}" \
  --query 'Instances[0].InstanceId' --output text

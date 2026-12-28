#!/bin/sh
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
destination="$repo_root/.deps/fr30xx-sdk"
revision=abb73b6022a6583febdcbb0cc3f40d3728660950
repository=https://gitee.com/qinyunti/fr3068-e-c-micropython.git

if [ ! -d "$destination/.git" ]; then
    mkdir -p "$repo_root/.deps"
    git clone --depth 1 --filter=blob:none --no-checkout "$repository" "$destination"
fi

if ! git -C "$destination" cat-file -e "$revision^{commit}" 2>/dev/null; then
    git -C "$destination" fetch --depth 1 --filter=blob:none origin "$revision"
fi

git -C "$destination" sparse-checkout set --no-cone \
    /LICENSE \
    /fr30xxc_sdk__202411/components/drivers/cmsis/ \
    /fr30xxc_sdk__202411/components/drivers/device/ \
    /fr30xxc_sdk__202411/components/drivers/peripheral/ \
    /fr30xxc_sdk__202411/components/modules/common/ \
    /fr30xxc_sdk__202411/components/modules/crc/ \
    /fr30xxc_sdk__202411/components/tools/ \
    /fr30xxc_sdk__202411/examples/common/btdm/

git -C "$destination" checkout --detach "$revision"

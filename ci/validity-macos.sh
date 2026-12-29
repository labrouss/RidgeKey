# Sourced by build-libfprint-macos.sh. Pin the exact sources used by the patches.
LIBFPRINT_TAG=fa2892d9f854a811b1f160c832831858469a01fc
VALIDITY_DATA_REV=687c5ea51392582d5bcb1e4fa86eea0832a50c5f
OPENSSL_REV=286ddeaac037533bbdce65b3c689e3f7ffebf0f6
VALIDITY_IDS="06cb:009a 138a:00ab 06cb:00cb 06cb:00b7 06cb:00d2"

fetch_revision() {
  local dir="$WORK/$1" url="$2" revision="$3"
  if [ ! -d "$dir/.git" ]; then
    run git init -q "$dir"
    run git -C "$dir" remote add origin "$url"
  fi
  if ! git -C "$dir" cat-file -e "$revision^{commit}" 2>/dev/null; then
    run git -C "$dir" fetch --depth=1 "$url" "$revision"
    run git -C "$dir" checkout --detach "$revision"
  fi
  [ "$(git -C "$dir" rev-parse HEAD)" = "$revision" ] || die "Wrong revision in $dir"
}

prepare_validity() {
  fetch_revision libfprint "$LIBFPRINT_URL" "$LIBFPRINT_TAG"
  fetch_revision validity-data https://gitlab.freedesktop.org/ggiesen/libfprint-validity-data.git "$VALIDITY_DATA_REV"
  fetch_revision openssl https://github.com/openssl/openssl.git "$OPENSSL_REV"
  # The Apple assembler rejects the Intel AES-GCM assembly in this release.
  (cd "$WORK/openssl"
    run ./Configure --prefix="$PREFIX" --libdir=lib no-tests no-module no-asm shared
    run make -j"$(sysctl -n hw.ncpu)" build_libs
    run make install_dev
  )
  (cd "$WORK/validity-data"
    run make generate
    run make verify
  )
}

# Copy only the required files directly into the new bundle. A reused build
# prefix may contain old device directories or provisioning data.
bundle_validity_data() {
  local data="$WORK/validity-data/output" target="$1" id file
  mkdir -p "$target"
  for file in ca_pubkey.bin fw_pubkey_x.bin fw_pubkey_y.bin gwk_sign.bin \
              partition_sig_0090.bin partition_sig_standard.bin tls_password.bin; do
    cp "$data/$file" "$target/"
  done
  for id in $VALIDITY_IDS; do
    mkdir -p "$target/${id/:/_}"
    # Only the provisioning path needs reset.bin. Omit the vendor reset payloads.
    for file in init.bin init_clean_slate.bin db_write_enable.bin; do
      cp "$data/${id/:/_}/$file" "$target/${id/:/_}/"
    done
  done
}

# Keep the USB ID and driver name pairs from the previous release. New
# entries are allowed, but each reader must have a single driver.
check_supported_devices() {
  local list="$1" baseline="$HERE/supported-devices-1.1.2.txt"
  awk -F ' [|] ' -v ids="$VALIDITY_IDS" '
    function fail(msg) { print msg > "/dev/stderr"; failed = 1 }
    NR == FNR { expected[$1] = $2; next }
    {
      if ($1 in actual) fail("Multiple drivers for " $1)
      actual[$1] = $2
    }
    END {
      for (id in expected)
        if (actual[id] != expected[id])
          fail("Missing or changed reader " id " (expected " expected[id] ")")
      count = split(ids, required, " ")
      for (i = 1; i <= count; i++)
        if (actual[required[i]] != "Validity VCSFW Fingerprint Sensor")
          fail("Missing Validity reader " required[i])
      exit failed
    }
  ' "$baseline" "$list"
}

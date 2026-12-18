#!/usr/bin/env python3
"""Apply the reviewed ESP-IDF I2C fix to a build-local IDF source copy."""
import argparse
import hashlib
from pathlib import Path

UPSTREAM_WITHOUT_TRANSACTION_RESET = {
    "a235f01f9bb2dd665624fb0fde57998a1c7446db1aaa32a75c487bba82723e49",
    "379fd2327b476647d76f907aca797cd6b0a1d9d28317141dfba16614227ff08e",  # v6.1.1
}
# Both upstream revisions already reset contains_read and clear stale interrupts.
# Their probe sequences are identical. Keep the review tied to file contents.
UPSTREAM_WITH_TRANSACTION_RESET = {
    "eca4d8ab16edbacc454d04a08cd69da6430831b88ba51fa9cbe4523f3e02662d",  # v6.2-beta1
    "46d46749f0186e4bd3ae369dc9fdf709c15a8d9afb1a18e2623c30c8a9a422c8",  # v6.3-dev ec0340e
}


def replace_once(text, before, after):
    if text.count(before) != 1:
        raise ValueError("ESP-IDF I2C source changed; review the receive/probe fix")
    return text.replace(before, after, 1)


def patch_source(text, upstream_resets_transaction=False):
    if not upstream_resets_transaction:
        text = replace_once(text,
            "    i2c_master->rx_cnt = 0;\n    i2c_master->read_len_static = 0;",
            "    i2c_master->rx_cnt = 0;\n"
            "    i2c_master->contains_read = false;\n"
            "    i2c_master->read_len_static = 0;")
    start = text.index("esp_err_t i2c_master_probe(")
    end = text.index("\nesp_err_t ", start + 1)
    probe = text[start:end]
    reset = "    bus_handle->trans_done = false;"
    if not upstream_resets_transaction:
        reset += "\n    bus_handle->contains_read = false;"
    probe = replace_once(probe, "    bus_handle->trans_done = false;", reset +
        "\n    // A failed read must not make this write-only probe drain RX.\n"
        "    bus_handle->read_len_static = 0;\n"
        "    bus_handle->rx_cnt = 0;\n"
        "    bus_handle->read_buf_pos = 0;")
    probe = replace_once(probe,
        "    bus_handle->i2c_trans = (i2c_transaction_t) {",
        "    // Interrupt-visible commands outlive this function's stack.\n"
        "    memcpy(bus_handle->i2c_ops, i2c_ops, sizeof(i2c_ops));\n"
        "    bus_handle->i2c_trans = (i2c_transaction_t) {")
    probe = replace_once(probe, "        .ops = i2c_ops,",
                         "        .ops = bus_handle->i2c_ops,")
    if not upstream_resets_transaction:
        probe = replace_once(probe,
            "    i2c_ll_enable_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);",
            "    i2c_ll_clear_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);\n"
            "    i2c_ll_enable_intr_mask(hal->dev, I2C_LL_MASTER_EVENT_INTR);")
    return text[:start] + probe + text[end:]


def prepare(source, output):
    data = source.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest not in UPSTREAM_WITHOUT_TRANSACTION_RESET and digest not in UPSTREAM_WITH_TRANSACTION_RESET:
        raise ValueError("Unreviewed ESP-IDF i2c_master.c; review the ESP-IDF I2C fix before upgrading IDF")
    patched = patch_source(data.decode(), digest in UPSTREAM_WITH_TRANSACTION_RESET).encode()
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_bytes() != patched:
        output.write_bytes(patched)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)

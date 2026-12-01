# PXA Wi-Fi component

Based on `78/esp-wifi-connect` 3.1.5, upstream revision
`493851d512684711fa9b6168843c112ca1f55eee`:
https://github.com/78/esp-wifi-connect

Upstream declares the MIT license in idf_component.yml. The original README,
component metadata and source attribution are retained. PXA maintains its
Wi-Fi manager/station adaptations here as an explicit local component.
Board manifests use override_path; do not patch managed_components or copy
registry checksum files into this directory.

Settings can queue a connection to a saved SSID without reading or re-entering
its password. The station resolves the password in the Wi-Fi event loop.
A successful manual connection becomes the default once it receives an IP
address. Automatic connection tries the default SSID's strongest visible
access point first, then the other saved candidates by signal strength.
Association and DHCP have a bounded wait. With no usable candidates, the
station backs off before rescanning.

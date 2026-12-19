# @BOARD@ board port

Edit only this board directory and simulator/profiles/@BOARD@.toml.
Read docs/zh-CN/boards/README.md and the existing pxa_board_port_t contract.
Verify hardware inventory, power and partitions before removing bring-up gates.
Use board check and scope check before building. Never change SDK interfaces or
other boards here. Review generated idf-<major.minor>.lock before committing.

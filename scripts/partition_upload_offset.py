import csv

Import("env")

partition_table = env.subst("$PARTITIONS_TABLE_CSV")
app_offset = None

with open(partition_table, newline="") as partitions:
    for row in csv.reader(partitions):
        if len(row) >= 5 and row[1].strip() == "app" and row[2].strip() == "ota_0":
            app_offset = row[3].strip()
            break

if not app_offset:
    raise RuntimeError(
        "The ota_0 partition must have an explicit offset in the partition table"
    )

env.Replace(ESP32_APP_OFFSET=app_offset)
env["INTEGRATION_EXTRA_DATA"]["application_offset"] = app_offset

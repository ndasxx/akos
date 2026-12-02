#!/bin/bash
# Removes leftover processes of the task-5 network version (after kill -9).
# UDP has no connections, so there is nothing else to clean, the only
# shared resources were the processes themselves and the UDP port, which
# is freed when the owner process dies.
echo "Завершение оставшихся процессов..."
pkill -f '^(./)?(server|tank_client|gun_client|monitor|control)( |$)' 2>/dev/null
sleep 0.3
echo "Готово."

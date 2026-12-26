# Post-build binary size gate (hard limit < 1,500,000 bytes, warning > 1,000,000 bytes)
function(sr_add_size_gate target_name)
    if(NOT WIN32)
        return()
    endif()

    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -Command
            "$p = '$<TARGET_FILE:${target_name}>'; $cfg = '$<CONFIG>'; if ($cfg -ne 'Debug' -and (Test-Path -LiteralPath $p)) { $len = (Get-Item -LiteralPath $p).Length; $kb = [math]::Round($len / 1024.0, 1); Write-Host ('[SR-GATE-1] Binary size: ' + $len + ' bytes (' + $kb + ' KB)'); if ($len -ge 1500000) { Write-Error ('FAIL: Binary exceeds 1.5 MB hard limit: ' + $len + ' bytes'); exit 1 }; if ($len -ge 1000000) { Write-Warning ('WARN: Binary exceeds 1.0 MB soft warning threshold: ' + $len + ' bytes') } }"
        VERBATIM
    )
endfunction()

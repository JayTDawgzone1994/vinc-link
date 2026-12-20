# Tcl commands wait for Ready and fail if a Module returns a nonzero result.
proc expect {args} {
    set until [expr {[clock milliseconds] + 3000}]
    while {[catch $args reason]} {
        if {[clock milliseconds] >= $until} {
            error "Timed out waiting for $args ($reason)"
        }
        after 10
    }
}

proc exercise {mode} {
    LinkReader
    LinkSource $mode
    set publisher [expr {$mode eq "link" ? "origin" : "simulator"}]
    reader empty
    reader arm
    $publisher A
    expect reader received 1 1
    $publisher B
    expect reader received 2 50001
    if {$mode eq "link"} {
        origin disconnect
        expect reader empty
        origin reconnect
        reader empty
    }
    $publisher C
    expect reader received 3 100001

    if {$mode eq "local"} {
        return
    }

    origin timeout
    origin stale
    expect reader empty
    origin fresh
    expect reader received 4 100002
    origin reboot
    expect reader empty
    origin fresh
    expect reader received 5 100003
    origin revokeFirst
    expect reader empty
    origin fresh
    expect reader received 6 100005
    reader pause
    origin commitFirst
    expect reader held
    expect reader empty
    origin fresh
    expect reader received 8 100007
    origin conflict
    expect reader empty
    origin fresh
    expect reader received 9 100008
    origin vibration
    expect reader vibration
    reader slow
    origin burst
    expect reader loss
    reader unsubscribe
    origin noDemand
    reader resubscribe
    origin renew
    expect reader renewed
}

set mode [lindex $argv 0]
if {[catch {exercise $mode} reason options]} {
    puts "FAIL $mode [dict get $options -errorinfo]"
} else {
    puts "PASS $mode"
}
exit

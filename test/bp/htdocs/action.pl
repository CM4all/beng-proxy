#!/usr/bin/perl -w
use strict;

# emulates php-cgi: this program is executed instead of the file, and
# it finds the file in SCRIPT_FILENAME

print "Content-type: text/plain\n\n";

my $script_filename = $ENV{SCRIPT_FILENAME};
$script_filename =~ s,^.*/,,;
print "SCRIPT_FILENAME=$script_filename ";

foreach my $key (qw(REQUEST_URI SCRIPT_NAME PATH_INFO QUERY_STRING)) {
    print "$key=$ENV{$key} " if exists $ENV{$key};
}

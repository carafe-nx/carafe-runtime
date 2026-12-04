SECTIONS
{
    .carafe_modules :
    {
        __start_carafe_modules = .;
        KEEP(*(.carafe_modules))
        __stop_carafe_modules = .;
    }
}
INSERT AFTER .data;

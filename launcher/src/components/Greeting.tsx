import { useEffect, useState } from "react";

import { accountName } from "../api";

// The head of Home, ported from the macOS launcher: who you are, and one line of
// what PrismShade is doing. The avatar is a monogram because the Windows side has
// no Roblox account to pull a picture from - the reference signs in, we do not.

function greeting(): string {
   const hour = new Date().getHours();

   if (hour < 12) return "Good morning";
   if (hour < 18) return "Good afternoon";

   return "Good evening";
}

interface GreetingProps {
   subtitle: string;
   // Right-hand slot, which Home fills with the accent picker.
   aside?: React.ReactNode;
}

export function Greeting({ subtitle, aside }: GreetingProps) {
   const [name, setName] = useState<string | null>(null);

   useEffect(() => {
      let cancelled = false;

      void accountName()
         .then((value) => {
            if (!cancelled) setName(value);
         })
         .catch(() => undefined);

      return () => {
         cancelled = true;
      };
   }, []);

   const initial = name?.trim().charAt(0).toUpperCase() ?? null;

   return (
      <header className="greeting">
         <span className="greeting__avatar" aria-hidden="true">
            {initial ?? <span className="greeting__avatar-mark" />}
         </span>

         <div className="greeting__text">
            <h1 className="greeting__title">
               {greeting()}
               {name !== null ? `, ${name}` : ""}
            </h1>
            <p className="greeting__subtitle">{subtitle}</p>
         </div>

         {aside !== undefined ? <div className="greeting__aside">{aside}</div> : null}
      </header>
   );
}
